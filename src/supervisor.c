/*
 * supervisor.c - Member 1: the Supervisor's event loop and shutdown.
 *
 * supervisor_run()    starts everything, then loops until production ends
 *                     or must stop, and returns the reason (LoopResult).
 *                     Each pass of the loop:
 *                       1. wait in poll() for reports / viewer bytes (100 ms max)
 *                       2. viewer bytes: 'R' ready, 'C' close request
 *                       3. SIGCHLD: reap exits and remember the report prefix
 *                       4. read reports -> Member 2 decisions -> classify exits
 *                       5. user shutdown requests (Ctrl+C / window close)
 *                       6. startup release, or processing timeouts
 *                       7. a snapshot for the viewer every 100 ms
 * supervisor_finish() performs the shutdown that matches the reason.
 *
 * Member 2 DECIDES (supervisor_decide, ...); this file only EXECUTES the
 * decisions (signals, commands) and records what happens in the log.
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/random.h>

#include "supervisor.h"
#include "process_manager.h"
#include "ipc.h"

#define POLL_MS          100    /* loop wake-up and snapshot period (10/s) */
#define MAX_REPORTS      64     /* reports handled per pass                */
#define STARTUP_SECONDS  5      /* every child must be ready by then       */

/* Shutdown deadlines, all measured with CLOCK_MONOTONIC */
#define DRAIN_SECONDS    60     /* safety limit for a user-requested drain  */
#define EXIT_SECONDS     5      /* cooperative exit after normal completion */
#define STOP_SECONDS     2      /* emergency: grace after CMD_STOP          */
#define TERM_SECONDS     2      /* SIGTERM -> SIGKILL                       */

/* The helpers of the loop return either KEEP_RUNNING or a LoopResult that
 * says why the loop must end. LoopResult values are all >= 0. */
#define KEEP_RUNNING     (-1)

/* Positions in the array given to poll() */
#define WATCH_REPORTS    0      /* report_pipe[0]: reports from the workers */
#define WATCH_VIEWER     1      /* close_pipe[0]:  'R' / 'C' from the viewer */

static SystemState state;               /* Member 2's state, owned here      */
static const Config *active_config;     /* the configuration of this run     */
static int batch_timeout;               /* fallback limit for Member 2       */

static int worker_ready[NUM_WORKERS];   /* MSG_WORKER_READY received         */
static int pause_sent[NUM_WORKERS];     /* SIGUSR1 sent, no SIGUSR2 yet      */
static int viewer_ready = 0;            /* 'R' received                      */
static int close_requests;
static int finalizing;
static int qc_shutdown_queued;
static uint64_t qc_shutdown_token;
static int snapshot_close_failed;
static int released = 0;               /* Reception got its start SIGUSR2   */

/* ================================================================== */
/* Small helpers                                                      */
/* ================================================================== */

/* Name of a ProcessType for the log */
static const char *process_name(int process)
{
    static const char *names[] = {
        "RECEPTION", "CLEANING", "WASHING", "CRUSHING", "MALAXATION",
        "PRESSING", "QUALITY_CONTROL", "SUPERVISOR"
    };
    return (process >= RECEPTION && process <= SUPERVISOR) ? names[process] : "UNKNOWN";
}

/* Name of a MessageType for the log */
static const char *message_name(int type)
{
    static const char *names[] = {
        "BATCH_RECEIVED", "STAGE_STARTED", "STAGE_COMPLETED", "SENSOR_UPDATE",
        "WARNING", "ERROR", "CONVEYOR_STOPPED", "CONVEYOR_STARTED",
        "END_OF_INPUT", "WORKER_FINISHED", "WORKER_READY"
    };
    return (type >= MSG_BATCH_RECEIVED && type <= MSG_WORKER_READY) ? names[type] : "UNKNOWN";
}

/*
 * Seconds on the CLOCK_MONOTONIC clock. Deadlines use this clock because
 * it only moves forward: changing the computer's date or time cannot make
 * a deadline expire early or never.
 */
static double now_seconds(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1000000000.0;
}

/* Turn a raw waitpid() status into "exit=N" or "signal=N" */
static void describe_status(int status, char *text, size_t size)
{
    if (WIFEXITED(status))
        snprintf(text, size, "exit=%d", WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        snprintf(text, size, "signal=%d", WTERMSIG(status));
    else
        snprintf(text, size, "status=%d", status);
}

/*
 * Stop all snapshot traffic. Closing our write end gives the viewer EOF,
 * which is its signal to exit. Afterwards snapshot_pipe[1] == -1 means
 * "no more snapshots" (see publish_snapshot). Safe to call twice.
 */
static void close_snapshot_pipe(void)
{
    if (snapshot_pipe[1] != -1) {
        if (close(snapshot_pipe[1]) == -1) {
            perror("close snapshot pipe");
            snapshot_close_failed = 1;
        }
        snapshot_pipe[1] = -1;
    }
}

static void log_child_exit(const ChildProc *child)
{
    char details[64];

    describe_status(child->status, details, sizeof(details));
    log_event(child->name, "EXITED", details);
}

/* Reap and log one child. NULL leaves errno as supplied by pm_reap_next(). */
static ChildProc *reap_and_log_exit(void)
{
    ChildProc *child = pm_reap_next();

    if (child != NULL)
        log_child_exit(child);
    return child;
}

/* ================================================================== */
/* Executing Member 2's decisions                                     */
/* ================================================================== */

/*
 * Send a pause (SIGUSR1) or resume (SIGUSR2) to one worker - only if it is
 * still running and has reported READY: before READY its handlers may not
 * be installed yet, and the default action of SIGUSR1 would kill it.
 * Returns 0 if sent, -1 if skipped or failed.
 */
static int signal_worker(int worker, int signal_number, const char *event)
{
    char details[64];

    snprintf(details, sizeof(details), "target=%s", process_name(worker));
    if (workers[worker].state != PROC_RUNNING || !worker_ready[worker]) {
        log_event("SUPERVISOR", "SIGNAL_SKIPPED", details);
        return -1;
    }
    if (kill(workers[worker].pid, signal_number) == -1) {
        perror("kill");
        log_event("SUPERVISOR", "SIGNAL_FAILED", details);
        return -1;
    }
    log_event("SUPERVISOR", event, details);
    return 0;
}

/*
 * Carry out one action chosen by Member 2.
 * Returns KEEP_RUNNING, or the LoopResult that ends the loop
 * (EMERGENCY_STOP -> LOOP_EMERGENCY, SHUTDOWN -> LOOP_PRODUCTION_DONE).
 */
static int execute_action(SupervisorAction action)
{
    char details[64];
    int target = action.target;
    int send_result;

    snprintf(details, sizeof(details), "target=%s", process_name(target));

    switch (action.type) {
    case ACTION_NONE:
        return KEEP_RUNNING;

    case ACTION_LOG_WARNING:
        log_event("SUPERVISOR", "WARNING", details);
        return KEEP_RUNNING;

    case ACTION_PAUSE_STAGE:            /* only on a real change (no repeats) */
        if (target >= RECEPTION && target <= PRESSING && !pause_sent[target] &&
            workers[target].state == PROC_RUNNING) {
            if (signal_worker(target, SIGUSR1, "PAUSE_STAGE") == -1)
                return LOOP_IPC_ERROR;
            pause_sent[target] = 1;
        }
        return KEEP_RUNNING;

    case ACTION_RESUME_STAGE:
        if (target >= RECEPTION && target <= PRESSING && pause_sent[target] &&
            workers[target].state == PROC_RUNNING) {
            if (signal_worker(target, SIGUSR2, "RESUME_STAGE") == -1)
                return LOOP_IPC_ERROR;
            pause_sent[target] = 0;
        }
        return KEEP_RUNNING;

    case ACTION_STOP_INPUT:             /* Reception: admit no new input */
        send_result = ipc_send_command(cmd_pipe[RECEPTION][1], CMD_SHUTDOWN);
        log_event("SUPERVISOR", send_result == IPC_OK ? "STOP_INPUT" : "STOP_INPUT_FAILED",
                  "target=RECEPTION");
        return KEEP_RUNNING;

    case ACTION_EMERGENCY_STOP:
        log_event("SUPERVISOR", "EMERGENCY_STOP", details);
        return LOOP_EMERGENCY;

    case ACTION_SHUTDOWN:
        log_event("SUPERVISOR", "SHUTDOWN", "production complete");
        return LOOP_PRODUCTION_DONE;
    }
    return KEEP_RUNNING;
}

/* ================================================================== */
/* Receiving from the workers and the viewer                          */
/* ================================================================== */

/* Write one valid report to the event log */
static void log_report(const Message *message)
{
    static const char *levels[] = { "NORMAL", "WARNING", "CRITICAL" };
    char details[128];

    switch (message->type) {
    case MSG_BATCH_RECEIVED:
    case MSG_STAGE_STARTED:
        snprintf(details, sizeof(details), "batch=%d", message->batch_id);
        break;
    case MSG_STAGE_COMPLETED:
        snprintf(details, sizeof(details), "batch=%d quantity=%.1f",
                 message->batch_id, message->quantity);
        break;
    case MSG_SENSOR_UPDATE:
        snprintf(details, sizeof(details), "section=%s temp=%.1f pressure=%.2f level=%s",
                 process_name(message->section), message->temperature,
                 message->pressure, levels[message->level]);
        break;
    case MSG_END_OF_INPUT:
        snprintf(details, sizeof(details), "count=%d", message->count);
        break;
    case MSG_WARNING:
    case MSG_ERROR:
        snprintf(details, sizeof(details), "code=%d", message->error_code);
        break;
    default:
        snprintf(details, sizeof(details), "-");
    }
    log_event(process_name(message->source), message_name(message->type), details);
}

/*
 * Log one valid report and give it to Member 2 as a SupervisorEvent (with
 * the time it was received), then execute Member 2's decision.
 * READY is a process fact for Member 1 only: it is recorded, not decided.
 * Returns KEEP_RUNNING or the LoopResult that ends the loop.
 */
static int handle_report(const Message *message)
{
    SupervisorEvent event;

    log_report(message);

    if (message->type == MSG_WORKER_READY) {
        worker_ready[message->source] = 1;
        return KEEP_RUNNING;
    }

    /* Production and conveyor events cannot change state before release.
     * QC may already be sampling while the last children initialize. */
    if (!released && ((message->type >= MSG_CONVEYOR_STOPPED &&
                       message->type <= MSG_WORKER_FINISHED) ||
                      message->type <= MSG_STAGE_COMPLETED)) {
        log_event("SUPERVISOR", "PRE_RELEASE_REPORT", process_name(message->source));
        if (message->type == MSG_CONVEYOR_STOPPED || message->type == MSG_CONVEYOR_STARTED)
            return KEEP_RUNNING;
        return LOOP_STARTUP_FAILED;
    }

    if (finalizing) {
        if (message->type == MSG_END_OF_INPUT)
            return production_end_input(&state, message) == 0 ? KEEP_RUNNING : LOOP_IPC_ERROR;
        if ((message->type == MSG_BATCH_RECEIVED && message->source == RECEPTION) ||
            (message->type == MSG_STAGE_COMPLETED && message->source == PRESSING &&
             !production_batch_admitted(&state, message->batch_id)))
            return LOOP_IPC_ERROR;
        if (message->type == MSG_WORKER_FINISHED) {
            int worker = message->source;

            if (worker == QUALITY_CONTROL &&
                (!qc_shutdown_queued || message->shutdown_token != qc_shutdown_token))
                return LOOP_IPC_ERROR;
            if (worker > RECEPTION && worker <= PRESSING &&
                state.worker_states[worker - 1] != MS_FINISHED)
                return LOOP_IPC_ERROR;
            system_state_update_worker(&state, worker, MS_FINISHED);
        }
        return KEEP_RUNNING;
    }

    memset(&event, 0, sizeof(event));
    event.message = *message;
    clock_gettime(CLOCK_MONOTONIC, &event.received_at);

    return execute_action(supervisor_decide(&event, &state,
                                            active_config->critical_limit, batch_timeout));
}

/* Read at most one budget of reports, counting complete records in the exit prefix. */
static int read_reports(int *report_fd, size_t *queued_reports)
{
    Message message;
    char details[64];
    int reports_read = 0;
    int receive_result, loop_result;

    while (*report_fd != -1 && reports_read < MAX_REPORTS) {
        receive_result = ipc_recv_report(*report_fd, &message);

        if (receive_result == IPC_NONE)
            break;                      /* nothing (complete) waiting */
        reports_read++;
        if (*queued_reports > 0 && (receive_result == IPC_OK || receive_result == IPC_INVALID))
            --*queued_reports;

        if (receive_result == IPC_OK) {
            loop_result = handle_report(&message);
            if (loop_result != KEEP_RUNNING)
                return loop_result;
        } else if (receive_result == IPC_INVALID) {
            snprintf(details, sizeof(details), "type=%d source=%d",
                     (int) message.type, (int) message.source);
            log_event("SUPERVISOR", "INVALID_REPORT", details);
            if (message.type == MSG_END_OF_INPUT ||
                (message.type == MSG_BATCH_RECEIVED && message.source == RECEPTION) ||
                (message.type == MSG_STAGE_COMPLETED && message.source == PRESSING))
                return LOOP_IPC_ERROR;
        } else if (receive_result == IPC_EOF) {
            log_event("SUPERVISOR", "REPORT_PIPE_CLOSED", "no worker can report");
            *report_fd = -1;
            *queued_reports = 0;
        } else {
            if (errno == 0)
                fprintf(stderr, "report pipe: truncated record\n");
            else
                perror("report pipe");
            log_event("SUPERVISOR", "REPORT_PIPE_ERROR", "-");
            return LOOP_IPC_ERROR;
        }
    }
    return KEEP_RUNNING;
}

/*
 * Handle the bytes waiting from the viewer: 'R' = OpenGL started,
 * 'C' = the user closed the window (counted in *close_requests and acted
 * on in supervisor_run). EOF alone is NOT a close request: the viewer
 * may have crashed, which the reaping code reports.
 * Returns KEEP_RUNNING or LOOP_IPC_ERROR.
 */
static int read_viewer(int *close_fd, int *close_requests)
{
    char viewer_byte;
    int receive_result = IPC_NONE;

    if (*close_fd == -1)
        return KEEP_RUNNING;

    for (int i = 0; i < MAX_REPORTS; i++) {
        receive_result = ipc_recv_viewer_msg(*close_fd, &viewer_byte);
        if (receive_result != IPC_OK && receive_result != IPC_INVALID)
            break;
        if (receive_result == IPC_INVALID) {
            log_event("VIEWER", "INVALID_MESSAGE", "-");
        } else if (viewer_byte == VIEWER_READY) {
            viewer_ready = 1;
            log_event("VIEWER", "READY", "-");
        } else {
            log_event("VIEWER", "CLOSE_REQUEST", "graceful shutdown");
            if (*close_requests < 2)
                (*close_requests)++;
        }
    }
    if (receive_result == IPC_EOF)
        *close_fd = -1;                 /* stop watching it */
    else if (receive_result == IPC_ERROR)
        return LOOP_IPC_ERROR;
    return KEEP_RUNNING;
}

static int reap_pending(ChildProc **pending, int *count)
{
    ChildProc *child;

    child_exited = 0;
    while ((child = reap_and_log_exit()) != NULL)
        pending[(*count)++] = child;
    return errno == 0 ? 0 : -1;
}

static int classify_exits(ChildProc **reaped_children, int reaped_count)
{
    ChildProc *child;
    int i, loop_result;

    for (i = 0; i < reaped_count; i++) {
        child = reaped_children[i];

        if (child == &viewer) {
            close_snapshot_pipe();      /* no more snapshots */
            if (!viewer_ready)
                return LOOP_STARTUP_FAILED;     /* OpenGL never started */
            continue;
        }

        if (!released)
            return LOOP_STARTUP_FAILED;
        loop_result = execute_action(supervisor_worker_exited(
                          &state, (ProcessType) (child - workers), child->status));
        if (loop_result != KEEP_RUNNING)
            return loop_result;
    }
    return KEEP_RUNNING;
}

/* ================================================================== */
/* Snapshot, startup release, commands                                */
/* ================================================================== */

/*
 * Build a Snapshot from its owners (Member 2's state, Member 1's child
 * table) and send it to the viewer. Best-effort: if the viewer is behind,
 * the pipe is full and this snapshot is simply skipped (IPC_NONE) - the
 * next one, 100 ms later, is newer anyway.
 */
static void publish_snapshot(void)
{
    Snapshot snapshot;
    int worker, stage, send_result;

    /* Nothing to send before 'R', or once the snapshot pipe is closed
     * (viewer exited, its pipe broke, or shutdown closed it) */
    if (!viewer_ready || snapshot_pipe[1] == -1)
        return;

    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.mode = state.mode;
    for (worker = 0; worker < NUM_WORKERS; worker++) {
        snapshot.worker_state[worker] = state.worker_states[worker];
        snapshot.worker_alive[worker] = (workers[worker].state == PROC_RUNNING);
    }
    snapshot.injected = state.injected;
    snapshot.completed = state.completed;
    for (stage = 0; stage < NUM_STAGES; stage++) {
        snapshot.temperature[stage] = state.latest_temperature[stage];
        snapshot.pressure[stage] = state.latest_pressure[stage];
        snapshot.level[stage] = state.latest_level[stage];
    }

    send_result = ipc_send_snapshot(snapshot_pipe[1], &snapshot);
    if (send_result == IPC_EOF || send_result == IPC_ERROR) {
        close_snapshot_pipe();
        log_event("VIEWER", "SNAPSHOT_FAILED", "continuing without graphics");
    }
}

/* Every child is ready: let Reception start injecting batches (it was
 * started paused, see run_worker_child in process_manager.c) */
static int release(void)
{
    if (signal_worker(RECEPTION, SIGUSR2, "START_INPUT") == -1)
        return -1;
    released = 1;
    system_state_set_mode(&state, SYSTEM_RUNNING);
    log_event("SUPERVISOR", "RELEASE", "all workers and viewer ready");
    return 0;
}

/* 1 when all 7 workers reported READY and the viewer sent 'R' */
static int all_ready(void)
{
    int worker;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (!worker_ready[worker])
            return 0;
    return viewer_ready;
}

/*
 * Send a shutdown command (CMD_STOP / CMD_SHUTDOWN) to one worker. The
 * command pipe is nonblocking, so this never waits.
 * IPC_OK means queued. IPC_NONE means the pipe was full. IPC_EOF means
 * the reader closed or the worker was already reaped.
 */
static int send_command(int worker, CommandType command)
{
    const char *command_name = (command == CMD_STOP) ? "CMD_STOP" : "CMD_SHUTDOWN";
    int send_result;

    if (workers[worker].state != PROC_RUNNING)
        return IPC_EOF;                 /* already reaped: nothing to send */

    if (worker == QUALITY_CONTROL) {
        uint64_t token = command == CMD_SHUTDOWN ? qc_shutdown_token : 0;
        send_result = ipc_send_qc_command(cmd_pipe[worker][1], command, token);
    } else {
        send_result = ipc_send_command(cmd_pipe[worker][1], command);
    }
    if (send_result == IPC_OK) {
        workers[worker].exit_expected = 1;
        log_event(workers[worker].name, command_name, "sent");
    } else {
        log_event(workers[worker].name, command_name,
                  send_result == IPC_NONE ? "NOT delivered: pipe full" :
                  send_result == IPC_EOF  ? "NOT delivered: worker gone" :
                                            "NOT delivered: error");
    }
    return send_result;
}

/* ================================================================== */
/* The event loop                                                     */
/* ================================================================== */

/*
 * Before the loop: Member 2's state (with the per-stage timeouts from the
 * configuration), the 8 children, then the log. The log is opened AFTER
 * fork() so that no child inherits it.
 * Returns 0, or -1 (startup failed).
 */
static int start_supervisor(const Config *config, const char *log_path)
{
    int stage;

    active_config = config;
    system_state_init(&state);
    batch_timeout = 1;
    for (stage = 0; stage < NUM_STAGES; stage++) {
        state.stage_timeout[stage] = config->stage_timeout[stage];
        if (config->stage_timeout[stage] > batch_timeout)
            batch_timeout = config->stage_timeout[stage];   /* fallback only */
    }

    if (pm_start_children(config) == -1)
        return -1;                      /* nothing left running */

    if (log_open(log_path) == -1)
        return -1;
    log_event("SUPERVISOR", "STARTED", "8 children created");
    return 0;
}

LoopResult supervisor_run(const Config *config, const char *log_path)
{
    struct pollfd watched[2];
    double start_time, now, last_snapshot_time;
    double drain_start_time = 0;
    int loop_result;
    int user_requests;
    ChildProc *pending[NUM_WORKERS + 1];
    int pending_count = 0;
    size_t queued_reports = 0;
    int report_result;
    int draining = 0;                   /* first user request: graceful drain    */
    int stop_input_result = IPC_NONE;

    if (start_supervisor(config, log_path) == -1)
        return LOOP_STARTUP_FAILED;

    watched[WATCH_REPORTS].fd = report_pipe[0];
    watched[WATCH_REPORTS].events = POLLIN;
    watched[WATCH_VIEWER].fd = close_pipe[0];
    watched[WATCH_VIEWER].events = POLLIN;
    start_time = last_snapshot_time = now_seconds();

    while (1) {
        /* 1. Sleep until a pipe has data or POLL_MS passes - no busy
         *    waiting. A signal (SIGCHLD, SIGINT) also ends the wait (EINTR). */
        if (poll(watched, 2, POLL_MS) == -1 && errno != EINTR) {
            perror("poll");
            return LOOP_IPC_ERROR;
        }

        loop_result = read_viewer(&watched[WATCH_VIEWER].fd, &close_requests);
        if (loop_result != KEEP_RUNNING)
            return loop_result;

        if (child_exited && pending_count == 0) {
            if (reap_pending(pending, &pending_count) == -1)
                return LOOP_IPC_ERROR;
            /* All final writes by these children precede this new prefix. */
            if (pending_count > 0)
                queued_reports = 0;
        }
        if (queued_reports == 0 &&
            ipc_count_queued_reports(watched[WATCH_REPORTS].fd, &queued_reports) == -1)
            return LOOP_IPC_ERROR;
        report_result = read_reports(&watched[WATCH_REPORTS].fd, &queued_reports);
        if (report_result != KEEP_RUNNING && report_result != LOOP_PRODUCTION_DONE)
            return report_result;
        if (pending_count > 0 && queued_reports == 0 && report_result == KEEP_RUNNING) {
            loop_result = classify_exits(pending, pending_count);
            pending_count = 0;
            if (loop_result != KEEP_RUNNING)
                return loop_result;
        }

        /* 5. User shutdown (Ctrl+C or window close): the 1st request
         *    drains the accepted batches, a 2nd one forces a stop */
        user_requests = shutdown_requested + close_requests;
        if (user_requests >= 2) {
            log_event("SUPERVISOR", "FORCED_STOP", "second shutdown request");
            return LOOP_USER_SHUTDOWN;
        }
        if (report_result == LOOP_PRODUCTION_DONE)
            return LOOP_PRODUCTION_DONE;
        if (user_requests == 1 && !draining) {
            if (!released) {            /* no batch exists yet: nothing to drain */
                log_event("SUPERVISOR", "SHUTDOWN_REQUEST", "before startup completed");
                return LOOP_USER_SHUTDOWN;
            }
            draining = 1;
            drain_start_time = now_seconds();
            log_event("SUPERVISOR", "DRAIN_STARTED",
                      shutdown_requested ? "Ctrl+C" : "window close");
        }
        /* Only Reception is told to stop (no new input); the other stages
         * finish their accepted batches through EOF. Retried while the
         * command could not be delivered (IPC_NONE: pipe full). */
        if (draining && !state.end_of_input && stop_input_result == IPC_NONE) {
            stop_input_result = send_command(RECEPTION, CMD_SHUTDOWN);
            if (stop_input_result != IPC_OK && stop_input_result != IPC_NONE &&
                stop_input_result != IPC_EOF)
                return LOOP_IPC_ERROR;
        }

        now = now_seconds();
        if (draining && now - drain_start_time > DRAIN_SECONDS) {
            log_event("SUPERVISOR", "DRAIN_TIMEOUT", "accepted batches not all completed");
            return LOOP_USER_SHUTDOWN;
        }

        /* 6. Before release: wait for every READY (bounded). After: timeouts */
        if (!released) {
            if (all_ready() && pending_count == 0) {
                if (release() == -1)
                    return LOOP_STARTUP_FAILED;
            } else if (now - start_time > STARTUP_SECONDS) {
                log_event("SUPERVISOR", "STARTUP_TIMEOUT", "a child never became ready");
                return LOOP_STARTUP_FAILED;
            }
        } else if (queued_reports == 0) {
            loop_result = execute_action(supervisor_check_timeouts(&state, batch_timeout));
            if (loop_result != KEEP_RUNNING)
                return loop_result;
        }

        /* 7. Snapshot for the viewer, about 10 per second */
        if (now - last_snapshot_time >= POLL_MS / 1000.0) {
            publish_snapshot();
            last_snapshot_time = now;
        }
    }
}

/* ================================================================== */
/* Shutdown                                                           */
/* ================================================================== */

/* How many children are still recorded as running */
static int running_children(void)
{
    int worker, count = 0;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (workers[worker].state == PROC_RUNNING)
            count++;
    if (viewer.state == PROC_RUNNING)
        count++;
    return count;
}

/* One log line per child that is about to receive `event` (SIGTERM/SIGKILL) */
static void log_running(const char *event)
{
    char details[32];
    int worker;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (workers[worker].state == PROC_RUNNING) {
            snprintf(details, sizeof(details), "pid=%d", (int) workers[worker].pid);
            log_event(workers[worker].name, event, details);
        }
    if (viewer.state == PROC_RUNNING) {
        snprintf(details, sizeof(details), "pid=%d", (int) viewer.pid);
        log_event("VIEWER", event, details);
    }
}

/* Poll, read a bounded batch, and reap until the deadline. On normal
 * finalization, read through report EOF even after the last child is reaped. */
static int wait_for_exits(double seconds, int *report_fd)
{
    struct pollfd watched[2] = {
        { .fd = *report_fd, .events = POLLIN },
        { .fd = finalizing ? close_pipe[0] : -1, .events = POLLIN }
    };
    double deadline = now_seconds() + seconds;
    size_t no_pending_exits = 0;
    Message message;

    while ((running_children() > 0 || (finalizing && watched[0].fd != -1)) &&
           now_seconds() < deadline) {
        if (poll(watched, 2, POLL_MS) == -1 && errno != EINTR)
            return -1;

        if (finalizing) {
            if (read_viewer(&watched[1].fd, &close_requests) != KEEP_RUNNING)
                return -1;
            if (shutdown_requested + close_requests >= 2) {
                log_event("SUPERVISOR", "FORCED_STOP", "second shutdown request");
                return -1;
            }
            if (!qc_shutdown_queued) {
                int result = send_command(QUALITY_CONTROL, CMD_SHUTDOWN);
                if (result != IPC_OK && result != IPC_NONE)
                    return -1;
                qc_shutdown_queued = (result == IPC_OK);
            }
            int report_result = read_reports(&watched[0].fd, &no_pending_exits);
            *report_fd = watched[0].fd;
            if (report_result != KEEP_RUNNING)
                return -1;
        } else {
            for (int i = 0; i < MAX_REPORTS && watched[0].fd != -1; i++) {
                int result = ipc_recv_report(watched[0].fd, &message);
                if (result == IPC_NONE)
                    break;
                if (result == IPC_OK)
                    log_report(&message);
                if (result == IPC_EOF || result == IPC_ERROR)
                    *report_fd = watched[0].fd = -1;
            }
        }

        child_exited = 0;
        while (reap_and_log_exit() != NULL)
            ;
        if (errno != 0)
            return -1;
    }
    /* The viewer may have queued its last close request just before reaping. */
    if (finalizing && read_viewer(&watched[1].fd, &close_requests) != KEEP_RUNNING)
        return -1;
    if (finalizing && shutdown_requested + close_requests >= 2) {
        log_event("SUPERVISOR", "FORCED_STOP", "second shutdown request");
        return -1;
    }
    if (running_children() != 0 || (finalizing && *report_fd != -1))
        return -1;
    return 0;
}

/* Remember which statuses are new so escalation doesn't log any exit twice. */
static int kill_and_log_exits(void)
{
    int was_running[NUM_WORKERS];
    int viewer_was_running = viewer.state == PROC_RUNNING;

    for (int worker = 0; worker < NUM_WORKERS; worker++)
        was_running[worker] = workers[worker].state == PROC_RUNNING;

    int result = pm_kill_and_reap_all();
    for (int worker = 0; worker < NUM_WORKERS; worker++)
        if (was_running[worker] && workers[worker].state == PROC_REAPED)
            log_child_exit(&workers[worker]);
    if (viewer_was_running && viewer.state == PROC_REAPED)
        log_child_exit(&viewer);
    if (result == -1)
        log_event("SUPERVISOR", "CLEANUP_FAILED", "could not reap every child");
    return result;
}

/*
 * For children that ignored the cooperative request: SIGTERM (can be
 * caught or ignored), wait TERM_SECONDS, then SIGKILL (cannot be ignored)
 * and a blocking reap. A child stuck in the kernel may delay this last wait.
 * Returns 0 if every child was reaped, -1 otherwise.
 */
static int escalate(int *report_fd)
{
    log_running("SIGTERM");
    pm_signal_all(SIGTERM);
    if (wait_for_exits(TERM_SECONDS, report_fd) == 0)
        return 0;

    log_running("SIGKILL");
    return kill_and_log_exits();
}

/*
 * Shut down according to why the loop ended (see supervisor.h):
 *   NORMAL (production complete): the production workers are already
 *     finishing through EOF, so they are only waited for; QC gets
 *     CMD_SHUTDOWN, the viewer the final snapshot and then EOF.
 *   EMERGENCY (emergency, IPC error, undrained user shutdown): CMD_STOP to
 *     every worker, because production must stop NOW.
 *   STARTUP FAILED: nothing was produced, the startup rollback is enough.
 * Whatever does not stop in time is escalated (SIGTERM, then SIGKILL).
 * Then every pipe is closed, Member 2's state freed and the log closed.
 * Returns 0 only if batch accounting and required worker lifecycles
 * are valid and cleanup succeeds.
 */
int supervisor_finish(LoopResult result)
{
    static const char *reasons[] = {
        "production complete", "user shutdown not drained", "emergency",
        "startup failed", "IPC error"
    };
    char details[64];
    int report_fd = report_pipe[0];
    int clean = 1;                      /* completion and cleanup checks passed */
    int worker, exit_code;

    snprintf(details, sizeof(details), "reason=%s", reasons[result]);
    log_event("SUPERVISOR", "SHUTDOWN_BEGIN", details);

    if (result == LOOP_STARTUP_FAILED) {
        log_running("SIGKILL");
        if (kill_and_log_exits() == -1)
            clean = 0;

    } else if (result == LOOP_PRODUCTION_DONE) {
        /* Counts can match before a paused stage has consumed upstream EOF. */
        for (worker = 0; worker < NUM_STAGES; worker++) {
            if (pause_sent[worker] && workers[worker].state == PROC_RUNNING) {
                if (signal_worker(worker, SIGUSR2, "RESUME_FOR_EOF") == 0)
                    pause_sent[worker] = 0;
                else
                    clean = 0;
            }
        }
        publish_snapshot();
        close_snapshot_pipe();
        finalizing = 1;
        int wait_result = -1;
        if (getentropy(&qc_shutdown_token, sizeof(qc_shutdown_token)) == -1) {
            perror("QC shutdown token");
        } else if (qc_shutdown_token != 0) {
            wait_result = wait_for_exits(EXIT_SECONDS, &report_fd);
        }
        finalizing = 0;
        if (wait_result != 0) {
            log_event("SUPERVISOR", "FINALIZATION_FAILED", "stopping remaining children");
            clean = 0;
            for (worker = 0; worker < NUM_WORKERS; worker++)
                send_command(worker, CMD_STOP);
            if (wait_for_exits(STOP_SECONDS, &report_fd) != 0)
                escalate(&report_fd);
        }
        if (!state.end_of_input || state.completed != state.injected || !qc_shutdown_queued)
            clean = 0;
        for (worker = 0; worker < NUM_WORKERS; worker++) {
            if (state.worker_states[worker] != MS_FINISHED ||
                workers[worker].state != PROC_REAPED ||
                !WIFEXITED(workers[worker].status) ||
                WEXITSTATUS(workers[worker].status) != 0) {
                log_event(workers[worker].name, "INVALID_COMPLETION", "expected FINISHED and exit=0");
                clean = 0;
            }
        }

    } else {
        for (worker = 0; worker < NUM_WORKERS; worker++)
            send_command(worker, CMD_STOP);
        close_snapshot_pipe();
        if (wait_for_exits(STOP_SECONDS, &report_fd) != 0) {
            if (escalate(&report_fd) == -1)
                clean = 0;
        }
    }

    if (running_children() != 0)
        clean = 0;                      /* should never happen */

    if (ipc_close_all() == -1 || snapshot_close_failed)
        clean = 0;
    system_state_destroy(&state);       /* safe to call more than once */

    exit_code = (result == LOOP_PRODUCTION_DONE && clean) ? 0 : 1;
    snprintf(details, sizeof(details), "reason=%s pre_close_status=%d", reasons[result], exit_code);
    log_event("SUPERVISOR", "SHUTDOWN_COMPLETE", details);
    if (log_close() == -1)
        return 1;
    return exit_code;
}
