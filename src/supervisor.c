// Run the Supervisor event loop and carry out shutdown.

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "supervisor.h"
#include "process_manager.h"
#include "ipc.h"

#define POLL_MS          100    // loop wake-up and snapshot period (10/s)
#define MAX_REPORTS      64     // reports handled per pass
#define STARTUP_SECONDS  5      // every child must be ready by then

// Shutdown deadlines, all measured with CLOCK_MONOTONIC
#define STOP_SECONDS     2      // emergency: grace after CMD_STOP
#define TERM_SECONDS     2      // SIGTERM -> SIGKILL

// Loop helpers return KEEP_RUNNING or a reason to stop.
#define KEEP_RUNNING     (-1)

// Positions in the array given to poll()
#define WATCH_REPORTS    0      // report_pipe[0]: reports from the workers
#define WATCH_VIEWER     1      // close_pipe[0]:  'R' / 'C' from the viewer

static SystemState state;               // Member 2's state, owned here
static const Config *active_config;     // the configuration of this run
static int batch_timeout;               // pipeline stall limit

static int worker_ready[NUM_WORKERS];   // MSG_WORKER_READY received
static int pause_sent[NUM_WORKERS];     // SIGUSR1 sent, no SIGUSR2 yet
static int viewer_ready = 0;            // 'R' received
static int close_requests;              // 'C' received (window close)
static int released = 0;                // Reception got its start SIGUSR2
static int finalizing;                  // normal shutdown in progress
static int close_failed;                // closing a Supervisor pipe end failed

// Helpers

// Name of a ProcessType for the log
static const char *process_name(int process)
{
    static const char *names[] = {
        "RECEPTION", "CLEANING", "WASHING", "CRUSHING", "MALAXATION",
        "PRESSING", "QUALITY_CONTROL", "SUPERVISOR"
    };
    return (process >= RECEPTION && process <= SUPERVISOR) ? names[process] : "UNKNOWN";
}

// Name of a MessageType for the log
static const char *message_name(int type)
{
    static const char *names[] = {
        "BATCH_RECEIVED", "STAGE_STARTED", "STAGE_COMPLETED", "SENSOR_UPDATE",
        "ERROR", "CONVEYOR_STOPPED", "CONVEYOR_STARTED",
        "END_OF_INPUT", "WORKER_FINISHED", "WORKER_READY"
    };
    return (type >= MSG_BATCH_RECEIVED && type <= MSG_WORKER_READY) ? names[type] : "UNKNOWN";
}

// Use monotonic time so wall-clock changes do not affect timeouts.
static double now_seconds(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1000000000.0;
}

static int progress_stalled(double now)
{
    double last_progress = state.last_progress.tv_sec + state.last_progress.tv_nsec / 1000000000.0;
    return now - last_progress >= batch_timeout;
}

// Turn a raw waitpid() status into "exit=N" or "signal=N"
static void describe_status(int status, char *text, size_t size)
{
    if (WIFEXITED(status))
        snprintf(text, size, "exit=%d", WEXITSTATUS(status));
    else if (WIFSIGNALED(status))
        snprintf(text, size, "signal=%d", WTERMSIG(status));
    else
        snprintf(text, size, "status=%d", status);
}

// Close a write end so the reader can receive EOF.
static void close_writer(int *fd)
{
    if (*fd != -1) {
        if (close(*fd) == -1) {
            perror("close pipe");
            close_failed = 1;
        }
        *fd = -1;
    }
}

static void log_child_exit(const ChildProc *child)
{
    char details[64];

    describe_status(child->status, details, sizeof(details));
    log_event(child->name, "EXITED", details);
}

// Worker actions

// Signal only ready workers, which have installed their handlers.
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

// Carry out the control module's decision.
static int execute_action(SupervisorAction action)
{
    char details[64];
    int target = action.target;

    snprintf(details, sizeof(details), "target=%s", process_name(target));

    switch (action.type) {
    case ACTION_NONE:
        return KEEP_RUNNING;

    case ACTION_LOG_WARNING:
        log_event("SUPERVISOR", "WARNING", details);
        return KEEP_RUNNING;

    case ACTION_PAUSE_STAGE:            // only on a real change (no repeats)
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

    case ACTION_EMERGENCY_STOP:
        log_event("SUPERVISOR", "EMERGENCY_STOP", details);
        return LOOP_EMERGENCY;

    case ACTION_SHUTDOWN:
        log_event("SUPERVISOR", "SHUTDOWN", "production complete");
        return LOOP_PRODUCTION_DONE;
    }
    return KEEP_RUNNING;
}

// Worker and viewer communication

// Write one valid report to the event log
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
        if (message->source == PRESSING)
            snprintf(details, sizeof(details),
                     "batch=%d quantity=%.1f oil=%.2f water=%.2f pomace=%.2f",
                     message->batch_id, message->quantity, message->oil,
                     message->vegetable_water, message->pomace);
        else
            snprintf(details, sizeof(details), "batch=%d quantity=%.1f",
                     message->batch_id, message->quantity);
        break;
    case MSG_SENSOR_UPDATE:
        snprintf(details, sizeof(details), "section=%s temp=%.1f pressure=%.2f level=%s batch=%d",
                 process_name(message->count - 1), message->temperature,
                 message->pressure, levels[message->level], message->batch_id);
        break;
    case MSG_END_OF_INPUT:
        snprintf(details, sizeof(details), "count=%d", message->count);
        break;
    case MSG_CONVEYOR_STOPPED:
    case MSG_CONVEYOR_STARTED:
        snprintf(details, sizeof(details), "container_kg=%.1f", message->quantity);
        break;
    case MSG_ERROR:
        if (message->batch_id > 0)
            snprintf(details, sizeof(details), "batch=%d", message->batch_id);
        else
            snprintf(details, sizeof(details), "-");
        break;
    default:
        snprintf(details, sizeof(details), "-");
    }
    log_event(process_name(message->source), message_name(message->type), details);
}

// Give one report to Member 2 and carry out its decision
static int decide(const Message *message)
{
    SupervisorEvent event = { .message = *message };

    return execute_action(supervisor_decide(&event, &state,
                                            active_config->critical_limit, batch_timeout));
}

// Accounting is complete. Accept only consistent repeats of accounting reports.
static int check_final_report(const Message *message)
{
    switch (message->type) {
    case MSG_END_OF_INPUT:
        return production_end_input(&state, message) == 0 ? KEEP_RUNNING : LOOP_IPC_ERROR;
    case MSG_BATCH_RECEIVED:
        return LOOP_IPC_ERROR;
    case MSG_STAGE_COMPLETED:
        if (message->source == PRESSING && production_record_completed(&state, message) != 1)
            return LOOP_IPC_ERROR;
        return KEEP_RUNNING;
    default:
        return KEEP_RUNNING;
    }
}

// Log the report and apply the control module's decision.
// The Supervisor tracks READY directly for startup.
static int handle_report(const Message *message)
{
    log_report(message);

    if (message->type == MSG_WORKER_READY) {
        worker_ready[message->source] = 1;
        return KEEP_RUNNING;
    }

    // Production and conveyor events cannot change state before release.
    if (!released && ((message->type >= MSG_CONVEYOR_STOPPED &&
                       message->type <= MSG_WORKER_FINISHED) ||
                      message->type <= MSG_STAGE_COMPLETED)) {
        log_event("SUPERVISOR", "PRE_RELEASE_REPORT", process_name(message->source));
        if (message->type == MSG_CONVEYOR_STOPPED || message->type == MSG_CONVEYOR_STARTED)
            return KEEP_RUNNING;
        return LOOP_STARTUP_FAILED;
    }

    // Continue deciding safety reports and validating FINISHED during finalization.
    if (finalizing && message->type != MSG_SENSOR_UPDATE && message->type != MSG_ERROR &&
        message->type != MSG_WORKER_FINISHED)
        return check_final_report(message);
    return decide(message);
}

// Limit each pass so shutdown requests and exits still get attention.
static int read_reports(int *report_fd)
{
    Message message;
    char details[64];
    int reports_read = 0;
    int receive_result, loop_result;

    while (*report_fd != -1 && reports_read < MAX_REPORTS) {
        receive_result = ipc_recv_report(*report_fd, &message);

        if (receive_result == IPC_NONE)
            break;                      // nothing (complete) waiting
        reports_read++;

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

// Read viewer readiness (R) and close requests (C).
// EOF may indicate a crash, so reaping checks the viewer's exit.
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
        *close_fd = -1;                 // stop watching it
    else if (receive_result == IPC_ERROR)
        return LOOP_IPC_ERROR;
    return KEEP_RUNNING;
}

static int reap_exits(void)
{
    ChildProc *child;

    child_exited = 0;
    while ((child = pm_reap_next()) != NULL) {
        log_child_exit(child);
        if (finalizing && child != &viewer)
            timeout_monitor_progress(&state);
    }
    return errno == 0 ? 0 : -1;
}

// Let final production reports take effect before judging worker exits.
static int check_exits(int reports_waiting)
{
    if (viewer.state == PROC_REAPED) {
        close_writer(&snapshot_pipe[1]);
        if (!viewer_ready)
            return LOOP_STARTUP_FAILED;
    }

    if (released && reports_waiting)
        return KEEP_RUNNING;

    for (int worker = 0; worker < NUM_WORKERS; worker++) {
        const ChildProc *child = &workers[worker];

        if (child->state != PROC_REAPED)
            continue;
        if (!released)
            return LOOP_STARTUP_FAILED;

        int result = execute_action(supervisor_worker_exited(&state, worker, child->status));
        if (result != KEEP_RUNNING)
            return result;
    }
    return KEEP_RUNNING;
}

// Snapshots and commands

// Skip a snapshot if the viewer is behind.
static void publish_snapshot(void)
{
    Snapshot snapshot;
    int worker, stage, send_result;

    // Wait for the viewer to be ready before sending snapshots.
    if (!viewer_ready || snapshot_pipe[1] == -1)
        return;

    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.mode = finalizing && state.mode == SYSTEM_FINISHED ? SYSTEM_DRAINING : state.mode;
    for (worker = 0; worker < NUM_WORKERS; worker++) {
        snapshot.worker_state[worker] = state.worker_states[worker];
        snapshot.worker_alive[worker] = (workers[worker].state == PROC_RUNNING);
    }
    snapshot.injected = state.injected;
    snapshot.completed = state.completed;
    snapshot.oil_produced = state.oil_produced;
    snapshot.vegetable_water_produced = state.vegetable_water_produced;
    snapshot.pomace_produced = state.pomace_produced;
    for (stage = 0; stage < NUM_STAGES; stage++) {
        snapshot.temperature[stage] = state.latest_temperature[stage];
        snapshot.pressure[stage] = state.latest_pressure[stage];
        snapshot.level[stage] = state.latest_level[stage];
    }

    send_result = ipc_send_snapshot(snapshot_pipe[1], &snapshot);
    if (send_result == IPC_EOF || send_result == IPC_ERROR) {
        close_writer(&snapshot_pipe[1]);
        log_event("VIEWER", "SNAPSHOT_FAILED", "continuing without graphics");
    }
}

// Release Reception after all children are ready.
static int release(void)
{
    if (signal_worker(RECEPTION, SIGUSR2, "START_INPUT") == -1)
        return -1;
    released = 1;
    system_state_set_mode(&state, SYSTEM_RUNNING);
    log_event("SUPERVISOR", "RELEASE", "all workers and viewer ready");
    return 0;
}

// 1 when all 7 workers reported READY and the viewer sent 'R'
static int all_ready(void)
{
    int worker;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (!worker_ready[worker])
            return 0;
    return viewer_ready;
}

// Send a shutdown command without blocking on a full pipe.
static int send_command(int worker, CommandType command)
{
    const char *command_name = (command == CMD_STOP) ? "CMD_STOP" : "CMD_SHUTDOWN";
    int send_result;

    if (workers[worker].state != PROC_RUNNING)
        return IPC_EOF;                 // already reaped: nothing to send

    send_result = ipc_send_command(cmd_pipe[worker][1], command);
    if (send_result == IPC_OK) {
        log_event(workers[worker].name, command_name, "sent");
    } else {
        log_event(workers[worker].name, command_name,
                  send_result == IPC_NONE ? "NOT delivered: pipe full" :
                  send_result == IPC_EOF  ? "NOT delivered: worker gone" :
                                            "NOT delivered: error");
    }
    return send_result;
}

// Event loop

// Open the log after forking so children do not inherit it.
static int start_supervisor(const Config *config, const char *log_path)
{
    int stage;

    active_config = config;
    system_state_init(&state);
    batch_timeout = 1;
    for (stage = 0; stage < NUM_STAGES; stage++) {
        state.stage_timeout[stage] = config->stage_timeout[stage];
        if (config->stage_timeout[stage] > batch_timeout)
            batch_timeout = config->stage_timeout[stage];
    }

    if (pm_start_children(config) == -1)
        return -1;                      // nothing left running

    if (log_open(log_path) == -1)
        return -1;
    log_event("SUPERVISOR", "STARTED", "8 children created");
    return 0;
}

LoopResult supervisor_run(const Config *config, const char *log_path)
{
    struct pollfd watched[2];
    double start_time, now, last_snapshot_time;
    int loop_result;
    int user_requests;
    int report_result;
    int draining = 0;                   // first user request: graceful drain
    int stop_input_result = IPC_NONE;

    if (start_supervisor(config, log_path) == -1)
        return LOOP_STARTUP_FAILED;

    watched[WATCH_REPORTS].fd = report_pipe[0];
    watched[WATCH_REPORTS].events = POLLIN;
    watched[WATCH_VIEWER].fd = close_pipe[0];
    watched[WATCH_VIEWER].events = POLLIN;
    start_time = last_snapshot_time = now_seconds();

    while (1) {
        // A pipe event or signal can wake poll early.
        if (poll(watched, 2, POLL_MS) == -1 && errno != EINTR) {
            perror("poll");
            return LOOP_IPC_ERROR;
        }

        report_result = read_reports(&watched[WATCH_REPORTS].fd);
        if (report_result != KEEP_RUNNING && report_result != LOOP_PRODUCTION_DONE)
            return report_result;
        if (child_exited && reap_exits() == -1)
            return LOOP_IPC_ERROR;

        // Read the viewer's final notification before judging its exit.
        loop_result = read_viewer(&watched[WATCH_VIEWER].fd, &close_requests);
        if (loop_result != KEEP_RUNNING)
            return loop_result;

        // Check after reaping so late FINISHED reports can be read first.
        struct pollfd reports = watched[WATCH_REPORTS];
        int reports_waiting = poll(&reports, 1, 0);
        if (reports_waiting == -1 && errno != EINTR)
            return LOOP_IPC_ERROR;
        if (report_result == KEEP_RUNNING) {
            loop_result = check_exits(reports_waiting != 0);
            if (loop_result != KEEP_RUNNING)
                return loop_result;
        }

        // The first request drains accepted batches. The second forces a stop.
        user_requests = shutdown_requested + close_requests;
        if (user_requests >= 2) {
            log_event("SUPERVISOR", "FORCED_STOP", "second shutdown request");
            return LOOP_USER_SHUTDOWN;
        }
        if (report_result == LOOP_PRODUCTION_DONE)
            return LOOP_PRODUCTION_DONE;
        if (user_requests == 1 && !draining) {
            if (!released) {            // no batch exists yet: nothing to drain
                log_event("SUPERVISOR", "SHUTDOWN_REQUEST", "before startup completed");
                return LOOP_USER_SHUTDOWN;
            }
            draining = 1;
            timeout_monitor_progress(&state);
            log_event("SUPERVISOR", "DRAIN_STARTED",
                      shutdown_requested ? "Ctrl+C" : "window close");
        }
        // Stop new input at Reception and retry if its command pipe is full.
        if (draining && !state.end_of_input && stop_input_result == IPC_NONE) {
            stop_input_result = send_command(RECEPTION, CMD_SHUTDOWN);
            if (stop_input_result != IPC_OK && stop_input_result != IPC_NONE &&
                stop_input_result != IPC_EOF)
                return LOOP_IPC_ERROR;
        }

        now = now_seconds();
        // Check startup readiness or monitor production timeouts.
        if (!released) {
            if (all_ready()) {
                if (release() == -1)
                    return LOOP_STARTUP_FAILED;
            } else if (now - start_time > STARTUP_SECONDS) {
                log_event("SUPERVISOR", "STARTUP_TIMEOUT", "a child never became ready");
                return LOOP_STARTUP_FAILED;
            }
        } else if (reports_waiting == 0) {
            loop_result = execute_action(supervisor_check_timeouts(&state, batch_timeout));
            if (loop_result != KEEP_RUNNING)
                return loop_result;

            // Reception must acknowledge shutdown even when no batches are outstanding.
            if (draining && !state.end_of_input && progress_stalled(now)) {
                log_event("RECEPTION", "SHUTDOWN_STALLED", "no progress before END_OF_INPUT");
                return LOOP_EMERGENCY;
            }
        }

        // Publish snapshots about ten times a second.
        if (now - last_snapshot_time >= POLL_MS / 1000.0) {
            publish_snapshot();
            last_snapshot_time = now;
        }
    }
}

// Shutdown

// How many children are still recorded as running
static int running_workers(void)
{
    int worker, count = 0;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (workers[worker].state == PROC_RUNNING)
            count++;
    return count;
}

static int running_children(void)
{
    return running_workers() + (viewer.state == PROC_RUNNING);
}

// One log line per child that is about to receive `event` (SIGTERM/SIGKILL)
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

// Wait briefly for children to exit while logging any remaining reports.
static int wait_for_exits(double seconds, int *report_fd)
{
    struct pollfd watched = { .fd = *report_fd, .events = POLLIN };
    double deadline = now_seconds() + seconds;
    Message message;

    while (running_children() > 0 && now_seconds() < deadline) {
        if (poll(&watched, 1, POLL_MS) == -1 && errno != EINTR)
            return -1;
        for (int i = 0; i < MAX_REPORTS && watched.fd != -1; i++) {
            int result = ipc_recv_report(watched.fd, &message);
            if (result == IPC_NONE)
                break;
            if (result == IPC_OK)
                log_report(&message);
            if (result == IPC_EOF || result == IPC_ERROR)
                *report_fd = watched.fd = -1;
        }
        if (reap_exits() == -1)
            return -1;
    }
    return running_children() == 0 ? 0 : -1;
}

static int worker_exited_cleanly(int worker)
{
    const ChildProc *child = &workers[worker];
    return child->state == PROC_REAPED && WIFEXITED(child->status) && WEXITSTATUS(child->status) == 0;
}

// Process remaining reports and wait for worker exits and report EOF.
// Late QC results can still trigger an emergency.
static int finalize_production(int *report_fd)
{
    struct pollfd watched[2] = {
        { .fd = *report_fd, .events = POLLIN },
        { .fd = close_pipe[0], .events = POLLIN }
    };
    timeout_monitor_progress(&state);

    for (;;) {
        if (poll(watched, 2, POLL_MS) == -1 && errno != EINTR)
            return -1;
        if (read_viewer(&watched[1].fd, &close_requests) != KEEP_RUNNING)
            return -1;
        if (shutdown_requested + close_requests >= 2) {
            log_event("SUPERVISOR", "FORCED_STOP", "second shutdown request");
            return -1;
        }

        if (reap_exits() == -1)
            return -1;
        int report_result = read_reports(&watched[0].fd);
        *report_fd = watched[0].fd;
        if (report_result != KEEP_RUNNING)
            return -1;

        if (running_workers() == 0 && watched[0].fd == -1)
            return 0;

        // Check for unread FINISHED reports after reaping.
        struct pollfd reports = watched[0];
        int reports_waiting = poll(&reports, 1, 0);
        if (reports_waiting == -1 && errno != EINTR)
            return -1;
        for (int worker = 0; worker < NUM_WORKERS; worker++) {
            if (workers[worker].state == PROC_REAPED &&
                (!worker_exited_cleanly(worker) ||
                 (reports_waiting == 0 && state.worker_states[worker] != MS_FINISHED)))
                return -1;
        }

        if (reports_waiting == 0 && progress_stalled(now_seconds())) {
            log_event("SUPERVISOR", "FINALIZATION_STALLED", "no worker or QC progress");
            return -1;
        }
    }
}

// Stages stop cooperatively. QC may be waiting for report space.
static void stop_workers(void)
{
    if (pm_signal_qc(SIGTERM))
        log_event("QUALITY_CONTROL", "SIGTERM", "emergency stop");
    for (int worker = 0; worker < NUM_STAGES; worker++)
        send_command(worker, CMD_STOP);
}

// Print and log the production totals from counted Pressing reports.
static void report_production_summary(void)
{
    char details[128];

    printf("\nProduction Summary\n"
           "Batches completed: %d (admitted: %d)\n"
           "Total olive oil: %.2f kg\n"
           "Total vegetable water: %.2f kg\n"
           "Total pomace: %.2f kg\n",
           state.completed, state.injected, state.oil_produced,
           state.vegetable_water_produced, state.pomace_produced);
    fflush(stdout);
    snprintf(details, sizeof(details),
             "completed=%d admitted=%d oil=%.2f water=%.2f pomace=%.2f",
             state.completed, state.injected, state.oil_produced,
             state.vegetable_water_produced, state.pomace_produced);
    log_event("SUPERVISOR", "PRODUCTION_SUMMARY", details);
}

// Remember which statuses are new so escalation doesn't log any exit twice.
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

// Escalate to SIGTERM, then SIGKILL, and reap the remaining children.
static int escalate(int *report_fd)
{
    log_running("SIGTERM");
    pm_signal_all(SIGTERM);
    if (wait_for_exits(TERM_SECONDS, report_fd) == 0)
        return 0;

    log_running("SIGKILL");
    return kill_and_log_exits();
}

// Finish through EOF on success. Stop workers on an emergency or forced exit.
int supervisor_finish(LoopResult result)
{
    static const char *reasons[] = {
        "production complete", "user shutdown not drained", "emergency",
        "startup failed", "IPC error"
    };
    char details[96];
    int report_fd = report_pipe[0];
    int clean = 1;                      // completion and cleanup checks passed
    int worker, exit_code;

    snprintf(details, sizeof(details), "reason=%s", reasons[result]);
    log_event("SUPERVISOR", "SHUTDOWN_BEGIN", details);

    if (result == LOOP_STARTUP_FAILED) {
        log_running("SIGKILL");
        if (kill_and_log_exits() == -1)
            clean = 0;

    } else if (result == LOOP_PRODUCTION_DONE) {
        // Counts can match before a paused stage has consumed upstream EOF.
        for (worker = 0; worker < NUM_STAGES; worker++) {
            if (pause_sent[worker] && workers[worker].state == PROC_RUNNING) {
                if (signal_worker(worker, SIGUSR2, "RESUME_FOR_EOF") == 0)
                    pause_sent[worker] = 0;
                else
                    clean = 0;
            }
        }
        finalizing = 1;
        publish_snapshot();
        int wait_result = finalize_production(&report_fd);
        finalizing = 0;
        if (wait_result != 0) {
            log_event("SUPERVISOR", "FINALIZATION_FAILED", "stopping remaining children");
            clean = 0;
            if (state.mode == SYSTEM_EMERGENCY)
                result = LOOP_EMERGENCY;
            stop_workers();
        }
        if (!state.end_of_input || state.completed != state.injected)
            clean = 0;
        for (worker = 0; worker < NUM_WORKERS; worker++) {
            if (state.worker_states[worker] != MS_FINISHED ||
                !worker_exited_cleanly(worker)) {
                log_event(workers[worker].name, "INVALID_COMPLETION", "expected FINISHED and exit=0");
                clean = 0;
            }
        }
    } else {
        stop_workers();
    }

    if (result != LOOP_STARTUP_FAILED) {
        if (result == LOOP_EMERGENCY)
            state.mode = SYSTEM_EMERGENCY;
        else if (result != LOOP_PRODUCTION_DONE || !clean)
            state.mode = SYSTEM_SHUTTING_DOWN;

        // Send the final state before closing the viewer pipe.
        publish_snapshot();
        close_writer(&snapshot_pipe[1]);
        if (wait_for_exits(STOP_SECONDS, &report_fd) != 0) {
            if (escalate(&report_fd) == -1 || result == LOOP_PRODUCTION_DONE)
                clean = 0;
        }
    }

    if (running_children() != 0)
        clean = 0;                      // should never happen

    if (result != LOOP_STARTUP_FAILED)  // nothing is produced before release
        report_production_summary();

    if (ipc_close_all() == -1 || close_failed)
        clean = 0;
    system_state_destroy(&state);       // safe to call more than once

    exit_code = (result == LOOP_PRODUCTION_DONE && clean) ? 0 : 1;
    snprintf(details, sizeof(details), "reason=%s pre_close_status=%d",
             reasons[result], exit_code);
    log_event("SUPERVISOR", "SHUTDOWN_COMPLETE", details);
    if (log_close() == -1)
        return 1;
    return exit_code;
}
