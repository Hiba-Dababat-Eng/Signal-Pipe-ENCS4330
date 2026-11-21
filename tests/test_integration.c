/*
 * test_integration.c - TEST ONLY: Member 1 + Member 2 merge checks.
 *
 * Builds one program from both members' modules, so linking itself checks
 * for duplicate symbols and conflicting declarations.
 *
 * Exit code: 0 = all checks passed, otherwise the failed check group:
 *   1 shared header compatibility        4 normal worker completion
 *   5 premature / unexpected completion  6 batch transport + poll pattern
 *   7 sensor readings kept for snapshot  10 final report before exit (N9)
 *  11 worker-exit decisions              12 whole batches under load
 *  13 end-of-input count check           14 per-stage timeouts + pauses
 *   Killed by SIGALRM = something blocked that must not block.
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "process_manager.h"
#include "ipc.h"
#include "protocol.h"
#include "supervisor.h"

#define CHECK(num, cond) \
    do { if (!(cond)) { fprintf(stderr, "test_integration: check %d failed (line %d)\n", num, __LINE__); return num; } } while (0)

/* 1: shared constants agree with the nine-process architecture */
_Static_assert(NUM_WORKERS == 7, "seven production/QC workers");
_Static_assert(NUM_STAGES == 6, "six production stages");
_Static_assert(NUM_PROCESSES == 9, "Supervisor + 7 workers + viewer");
_Static_assert(MSG_WORKER_READY == MSG_WORKER_FINISHED + 1, "READY appended");
_Static_assert(sizeof(Snapshot) <= PIPE_BUF, "snapshot fits one atomic write");

/* Feed one report to Member 2's decision logic */
static SupervisorAction decide(SystemState *s, MessageType type, ProcessType source,
                               int batch_id, int count)
{
    SupervisorEvent event;

    memset(&event, 0, sizeof(event));
    event.message.type = type;
    event.message.source = source;
    event.message.batch_id = batch_id;
    event.message.count = count;
    return supervisor_decide(&event, s, 3, 10);
}

/* Two batches injected and end of input reported: mode becomes DRAINING */
static int start_draining(SystemState *s)
{
    CHECK(4, system_state_init(s) == 0);
    decide(s, MSG_BATCH_RECEIVED, RECEPTION, 1, 0);
    decide(s, MSG_BATCH_RECEIVED, RECEPTION, 2, 0);
    CHECK(4, decide(s, MSG_END_OF_INPUT, RECEPTION, 0, 2).type == ACTION_NONE);
    CHECK(4, s->mode == SYSTEM_DRAINING);
    return 0;
}

/* 4: stages finish one after another during normal draining */
static int test_normal_completion(void)
{
    SystemState s;
    int r;

    if ((r = start_draining(&s)) != 0)
        return r;

    /* Reception finishes after end of input */
    CHECK(4, decide(&s, MSG_WORKER_FINISHED, RECEPTION, 0, 0).type == ACTION_NONE);
    CHECK(4, s.worker_states[RECEPTION] == MS_FINISHED && s.mode == SYSTEM_DRAINING);

    /* Cleaning finishes while Washing ... Pressing are still busy */
    CHECK(4, decide(&s, MSG_WORKER_FINISHED, CLEANING, 0, 0).type == ACTION_NONE);
    decide(&s, MSG_STAGE_STARTED, PRESSING, 1, 0);
    CHECK(4, decide(&s, MSG_STAGE_COMPLETED, PRESSING, 1, 0).type == ACTION_NONE);
    CHECK(4, decide(&s, MSG_WORKER_FINISHED, WASHING, 0, 0).type == ACTION_NONE);
    CHECK(4, decide(&s, MSG_WORKER_FINISHED, CRUSHING, 0, 0).type == ACTION_NONE);
    CHECK(4, decide(&s, MSG_WORKER_FINISHED, MALAXATION, 0, 0).type == ACTION_NONE);
    CHECK(4, s.mode == SYSTEM_DRAINING && !s.shutting_down);

    /* Pressing completes the final batch: normal shutdown, then finishes */
    decide(&s, MSG_STAGE_STARTED, PRESSING, 2, 0);
    CHECK(4, decide(&s, MSG_STAGE_COMPLETED, PRESSING, 2, 0).type == ACTION_SHUTDOWN);
    CHECK(4, decide(&s, MSG_WORKER_FINISHED, PRESSING, 0, 0).type == ACTION_NONE);
    CHECK(4, s.mode == SYSTEM_FINISHED);

    system_state_destroy(&s);
    return 0;
}

/* 5: finishing out of order or too early is still an emergency */
static int test_premature_completion(void)
{
    SystemState s;
    SupervisorAction a;
    int r;

    /* Before end of input */
    CHECK(5, system_state_init(&s) == 0);
    decide(&s, MSG_BATCH_RECEIVED, RECEPTION, 1, 0);
    a = decide(&s, MSG_WORKER_FINISHED, RECEPTION, 0, 0);
    CHECK(5, a.type == ACTION_EMERGENCY_STOP && s.mode == SYSTEM_EMERGENCY);
    system_state_destroy(&s);

    /* Washing finishes while Cleaning (upstream) has not */
    if ((r = start_draining(&s)) != 0)
        return r;
    decide(&s, MSG_WORKER_FINISHED, RECEPTION, 0, 0);
    a = decide(&s, MSG_WORKER_FINISHED, WASHING, 0, 0);
    CHECK(5, a.type == ACTION_EMERGENCY_STOP && s.mode == SYSTEM_EMERGENCY);
    system_state_destroy(&s);

    /* Quality Control never finishes during draining */
    if ((r = start_draining(&s)) != 0)
        return r;
    a = decide(&s, MSG_WORKER_FINISHED, QUALITY_CONTROL, 0, 0);
    CHECK(5, a.type == ACTION_EMERGENCY_STOP);
    system_state_destroy(&s);

    /* Pressing finishes in order but batches are missing */
    if ((r = start_draining(&s)) != 0)
        return r;
    decide(&s, MSG_WORKER_FINISHED, RECEPTION, 0, 0);
    decide(&s, MSG_WORKER_FINISHED, CLEANING, 0, 0);
    decide(&s, MSG_WORKER_FINISHED, WASHING, 0, 0);
    decide(&s, MSG_WORKER_FINISHED, CRUSHING, 0, 0);
    decide(&s, MSG_WORKER_FINISHED, MALAXATION, 0, 0);
    a = decide(&s, MSG_WORKER_FINISHED, PRESSING, 0, 0);
    CHECK(5, a.type == ACTION_EMERGENCY_STOP);
    system_state_destroy(&s);

    /* A crash sends no FINISHED report: the process facts show it.
     * (Turning a reaped crash into a decision is Component 5's job.) */
    pid_t pid = fork();
    int status;
    if (pid == 0) {
        raise(SIGKILL);
        _exit(0);
    }
    CHECK(5, waitpid(pid, &status, 0) == pid);
    CHECK(5, WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    return 0;
}

/* 6: the stage calling pattern - poll in_fd and cmd_fd, then read */
static int test_batch_pattern(void)
{
    int in[2], cmd[2];
    struct pollfd p[2];
    Batch b, out;
    CommandType c;

    if (pipe(in) == -1 || pipe(cmd) == -1)
        return 6;
    fcntl(cmd[0], F_SETFL, fcntl(cmd[0], F_GETFL) | O_NONBLOCK);  /* as ipc_create_pipes */
    fcntl(cmd[1], F_SETFL, fcntl(cmd[1], F_GETFL) | O_NONBLOCK);

    p[0].fd = in[0];  p[0].events = POLLIN;
    p[1].fd = cmd[0]; p[1].events = POLLIN;
    alarm(5);

    CHECK(6, poll(p, 2, 200) == 0);                     /* nothing: bounded wait */

    CHECK(6, ipc_send_command(cmd[1], CMD_STOP) == IPC_OK);
    CHECK(6, poll(p, 2, 200) == 1 && (p[1].revents & POLLIN) && !p[0].revents);
    CHECK(6, ipc_recv_command(cmd[0], &c) == IPC_OK && c == CMD_STOP);

    memset(&b, 0, sizeof(b));
    b.batch_id = 4;
    b.current_quantity = 80.0f;
    CHECK(6, ipc_send_batch(in[1], &b) == IPC_OK);
    CHECK(6, poll(p, 2, 200) == 1 && (p[0].revents & POLLIN));
    CHECK(6, ipc_recv_batch(in[0], &out) == IPC_OK && out.batch_id == 4 &&
             out.current_quantity == 80.0f);

    close(in[1]);                                       /* upstream finished */
    CHECK(6, poll(p, 2, 200) == 1 && (p[0].revents & POLLHUP));
    CHECK(6, ipc_recv_batch(in[0], &out) == IPC_EOF);

    alarm(0);
    close(in[0]);
    close(cmd[0]);
    close(cmd[1]);
    return 0;
}

/* 7: latest sensor readings are kept and reach the viewer in a Snapshot */
static int test_sensor_snapshot(void)
{
    SystemState s;
    SupervisorEvent e;
    Snapshot snap, got;
    int k, p[2];

    CHECK(7, system_state_init(&s) == 0);
    for (k = 0; k < NUM_STAGES; k++)
        CHECK(7, s.latest_temperature[k] == SENSOR_NO_READING &&
                 s.latest_pressure[k] == SENSOR_NO_READING &&
                 s.latest_level[k] == LEVEL_NORMAL);

    memset(&e, 0, sizeof(e));
    e.message.type = MSG_SENSOR_UPDATE;
    e.message.source = QUALITY_CONTROL;
    e.message.section = WASHING;
    e.message.temperature = 31.5f;
    e.message.pressure = 2.25f;
    e.message.level = LEVEL_WARNING;
    CHECK(7, supervisor_decide(&e, &s, 3, 10).type == ACTION_LOG_WARNING);
    CHECK(7, s.latest_temperature[WASHING] == 31.5f &&
             s.latest_pressure[WASHING] == 2.25f &&
             s.latest_level[WASHING] == LEVEL_WARNING);
    CHECK(7, s.latest_temperature[CRUSHING] == SENSOR_NO_READING);

    /* Threshold behaviour unchanged: 3rd critical reading -> emergency */
    e.message.level = LEVEL_CRITICAL;
    e.message.temperature = 48.0f;
    CHECK(7, supervisor_decide(&e, &s, 3, 10).type == ACTION_LOG_WARNING);
    CHECK(7, supervisor_decide(&e, &s, 3, 10).type == ACTION_LOG_WARNING);
    CHECK(7, s.critical_counts[WASHING] == 2 && s.latest_level[WASHING] == LEVEL_CRITICAL &&
             s.latest_temperature[WASHING] == 48.0f);
    CHECK(7, supervisor_decide(&e, &s, 3, 10).type == ACTION_EMERGENCY_STOP);

    /* Every Snapshot field is available from its owner (test-only copy;
     * building and publishing snapshots is Component 5) */
    memset(&snap, 0, sizeof(snap));
    snap.mode = s.mode;
    for (k = 0; k < NUM_WORKERS; k++) {
        snap.worker_state[k] = s.worker_states[k];
        snap.worker_alive[k] = (workers[k].state == PROC_RUNNING);
    }
    snap.injected = s.injected;
    snap.completed = s.completed;
    for (k = 0; k < NUM_STAGES; k++) {
        snap.temperature[k] = s.latest_temperature[k];
        snap.pressure[k] = s.latest_pressure[k];
        snap.level[k] = s.latest_level[k];
    }

    if (pipe(p) == -1)
        return 7;
    fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
    fcntl(p[1], F_SETFL, fcntl(p[1], F_GETFL) | O_NONBLOCK);
    CHECK(7, ipc_send_snapshot(p[1], &snap) == IPC_OK);
    CHECK(7, ipc_recv_snapshot(p[0], &got) == IPC_OK);
    CHECK(7, got.mode == SYSTEM_EMERGENCY && got.temperature[WASHING] == 48.0f &&
             got.level[WASHING] == LEVEL_CRITICAL &&
             got.temperature[PRESSING] == SENSOR_NO_READING);
    close(p[0]);
    close(p[1]);

    system_state_destroy(&s);
    return 0;
}

/* Observe two exits before consuming their queued final reports. The test
 * reaps Reception before starting Cleaning to fix report order without sleep. */
static int test_report_before_exit(void)
{
    SystemState s;
    SupervisorEvent event = {0};
    int report[2], status[2], result;
    size_t queued;

    if ((result = start_draining(&s)) != 0)
        return result;
    CHECK(10, pipe(report) == 0);
    CHECK(10, fcntl(report[0], F_SETFL, O_NONBLOCK) != -1);

    for (int worker = RECEPTION; worker <= CLEANING; worker++) {
        pid_t pid = fork();
        CHECK(10, pid >= 0);
        if (pid == 0) {
            Message message = { .type = MSG_WORKER_FINISHED, .source = worker };
            close(report[0]);
            _exit(ipc_send_report(report[1], &message) == IPC_OK ? 0 : 1);
        }
        CHECK(10, waitpid(pid, &status[worker], 0) == pid);
        CHECK(10, WIFEXITED(status[worker]) && WEXITSTATUS(status[worker]) == 0);
    }
    close(report[1]);
    CHECK(10, ipc_count_queued_reports(report[0], &queued) == 0 && queued == 2);

    for (int worker = RECEPTION; worker <= CLEANING; worker++) {
        CHECK(10, ipc_recv_report(report[0], &event.message) == IPC_OK);
        CHECK(10, event.message.type == MSG_WORKER_FINISHED && event.message.source == (ProcessType) worker);
        CHECK(10, supervisor_decide(&event, &s, 3, 10).type == ACTION_NONE);
    }
    for (int worker = RECEPTION; worker <= CLEANING; worker++) {
        CHECK(10, s.worker_states[worker] == MS_FINISHED);
        CHECK(10, supervisor_worker_exited(&s, worker, status[worker]).type == ACTION_NONE);
    }
    CHECK(10, ipc_recv_report(report[0], &event.message) == IPC_EOF);

    close(report[0]);
    system_state_destroy(&s);
    return 0;
}

/* Real waitpid() status of a child that exits with code, or dies from sig */
static int child_status(int code, int sig)
{
    pid_t pid;
    int status = 0;

    pid = fork();
    if (pid == 0) {
        if (sig != 0)
            raise(sig);
        _exit(code);
    }
    waitpid(pid, &status, 0);
    return status;
}

/* 11: supervisor_worker_exited() reconciles the exit with the reports */
static int test_worker_exit_decisions(void)
{
    SystemState s;
    SupervisorAction a;
    int r;

    /* FINISHED accepted during draining + exit code 0 -> normal */
    if ((r = start_draining(&s)) != 0)
        return r;
    decide(&s, MSG_WORKER_FINISHED, RECEPTION, 0, 0);
    a = supervisor_worker_exited(&s, RECEPTION, child_status(0, 0));
    CHECK(11, a.type == ACTION_NONE && s.mode == SYSTEM_DRAINING);

    /* Cleaning exits with code 0 but never reported FINISHED -> emergency */
    a = supervisor_worker_exited(&s, CLEANING, child_status(0, 0));
    CHECK(11, a.type == ACTION_EMERGENCY_STOP && a.target == CLEANING);
    CHECK(11, s.mode == SYSTEM_EMERGENCY && s.worker_states[CLEANING] == MS_ERROR);
    system_state_destroy(&s);

    /* Reported FINISHED but exit code 3 -> emergency */
    if ((r = start_draining(&s)) != 0)
        return r;
    decide(&s, MSG_WORKER_FINISHED, RECEPTION, 0, 0);
    a = supervisor_worker_exited(&s, RECEPTION, child_status(3, 0));
    CHECK(11, a.type == ACTION_EMERGENCY_STOP && a.target == RECEPTION);
    system_state_destroy(&s);

    /* Crash during normal draining (not shutdown) -> still an emergency */
    if ((r = start_draining(&s)) != 0)
        return r;
    CHECK(11, s.mode == SYSTEM_DRAINING && !s.shutting_down);
    a = supervisor_worker_exited(&s, MALAXATION, child_status(0, SIGSEGV));
    CHECK(11, a.type == ACTION_EMERGENCY_STOP && a.target == MALAXATION &&
              s.mode == SYSTEM_EMERGENCY);
    system_state_destroy(&s);

    /* Crash by signal while running -> emergency */
    CHECK(11, system_state_init(&s) == 0);
    a = supervisor_worker_exited(&s, WASHING, child_status(0, SIGSEGV));
    CHECK(11, a.type == ACTION_EMERGENCY_STOP && a.target == WASHING);
    system_state_destroy(&s);

    /* During shutdown, exits (even SIGTERM/SIGKILL ones) are expected */
    if ((r = start_draining(&s)) != 0)
        return r;
    s.shutting_down = 1;
    a = supervisor_worker_exited(&s, QUALITY_CONTROL, child_status(0, SIGTERM));
    CHECK(11, a.type == ACTION_NONE);
    system_state_destroy(&s);

    /* Not a worker -> warning only */
    CHECK(11, system_state_init(&s) == 0);
    CHECK(11, supervisor_worker_exited(&s, SUPERVISOR, 0).type == ACTION_LOG_WARNING);
    system_state_destroy(&s);
    return 0;
}

static void catch_usr1(int sig) { (void) sig; }

/* 12: a blocking ipc_send_batch() puts each Batch into the pipe whole,
 * even when it has to wait for space and is interrupted by signals, so
 * after poll() a plain read() always returns exactly one complete batch */
static int test_batch_atomic(void)
{
    int p[2], k, status;
    pid_t pid;
    struct pollfd pf;
    Batch b;
    ssize_t n;

    if (pipe(p) == -1)
        return 12;

    pid = fork();
    if (pid == 0) {                     /* writer stage */
        struct sigaction sa;
        sa.sa_handler = catch_usr1;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;                /* no SA_RESTART: write gets EINTR */
        sigaction(SIGUSR1, &sa, NULL);
        close(p[0]);
        memset(&b, 0, sizeof(b));
        for (k = 0; k < 20000; k++) {
            b.batch_id = k;
            if (ipc_send_batch(p[1], &b) != IPC_OK)
                _exit(1);
        }
        _exit(0);
    }
    close(p[1]);

    alarm(20);
    usleep(200000);                     /* let the pipe fill: writer blocks */
    pf.fd = p[0];
    pf.events = POLLIN;
    for (k = 0; k < 20000; k++) {
        if (k % 2000 == 0)
            kill(pid, SIGUSR1);         /* interrupt a (possibly) blocked write */
        CHECK(12, poll(&pf, 1, 5000) == 1);
        n = read(p[0], &b, sizeof(b));  /* plain read, no reassembly */
        CHECK(12, n == (ssize_t) sizeof(b) && b.batch_id == k);
    }
    CHECK(12, read(p[0], &b, sizeof(b)) == 0);   /* clean EOF after the last */
    alarm(0);

    CHECK(12, waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
              WEXITSTATUS(status) == 0);
    close(p[0]);
    return 0;
}

/* 13: end-of-input count must match the injected count */
static int test_end_of_input_count(void)
{
    SystemState s;
    SupervisorAction a;

    /* Matching count: normal draining */
    CHECK(13, system_state_init(&s) == 0);
    decide(&s, MSG_BATCH_RECEIVED, RECEPTION, 1, 0);
    decide(&s, MSG_BATCH_RECEIVED, RECEPTION, 2, 0);
    a = decide(&s, MSG_END_OF_INPUT, RECEPTION, 0, 2);
    CHECK(13, a.type == ACTION_NONE && s.mode == SYSTEM_DRAINING && !s.shutting_down);
    system_state_destroy(&s);

    /* Reception claims more than were reported */
    CHECK(13, system_state_init(&s) == 0);
    decide(&s, MSG_BATCH_RECEIVED, RECEPTION, 1, 0);
    decide(&s, MSG_BATCH_RECEIVED, RECEPTION, 2, 0);
    a = decide(&s, MSG_END_OF_INPUT, RECEPTION, 0, 3);
    CHECK(13, a.type == ACTION_EMERGENCY_STOP && a.target == RECEPTION);
    CHECK(13, s.mode == SYSTEM_EMERGENCY && s.shutting_down && s.injected == 2);
    system_state_destroy(&s);

    /* Reception claims fewer */
    CHECK(13, system_state_init(&s) == 0);
    decide(&s, MSG_BATCH_RECEIVED, RECEPTION, 1, 0);
    a = decide(&s, MSG_END_OF_INPUT, RECEPTION, 0, 0);
    CHECK(13, a.type == ACTION_EMERGENCY_STOP);
    system_state_destroy(&s);

    /* A negative terminal count is a production error */
    CHECK(13, system_state_init(&s) == 0);
    a = decide(&s, MSG_END_OF_INPUT, RECEPTION, 0, -1);
    CHECK(13, a.type == ACTION_EMERGENCY_STOP && s.mode == SYSTEM_EMERGENCY && !s.end_of_input);
    system_state_destroy(&s);
    return 0;
}

/* Move a timer's start (or a pause start) back by sec seconds:
 * simulates time passing without sleeping (as Member 2's tests do) */
static void ago(struct timespec *t, int sec)
{
    t->tv_sec -= sec;
}

/* Timer index of (stage, batch) */
static int timer_of(SystemState *s, ProcessType stage, int batch_id)
{
    for (int i = 0; i < s->timer_count; i++)
        if (s->timers[i].stage == stage && s->timers[i].batch_id == batch_id)
            return i;
    return -1;
}

/* 14: per-stage timeouts and pauses that do not count */
static int test_stage_timeouts(void)
{
    SystemState s;
    SupervisorAction a;
    int t;

    /* Dispatch the pending completion before checking the expired timer. */
    CHECK(14, system_state_init(&s) == 0);
    decide(&s, MSG_STAGE_STARTED, CRUSHING, 1, 0);
    ago(&s.timers[0].started_at, 20);
    decide(&s, MSG_SENSOR_UPDATE, QUALITY_CONTROL, 0, 0);
    CHECK(14, decide(&s, MSG_STAGE_COMPLETED, CRUSHING, 1, 0).type == ACTION_NONE);
    CHECK(14, supervisor_check_timeouts(&s, 10).type == ACTION_NONE);
    for (int batch_id = 2; batch_id < 100; batch_id++) {
        CHECK(14, decide(&s, MSG_STAGE_STARTED, CRUSHING, batch_id, 0).type == ACTION_NONE);
        CHECK(14, decide(&s, MSG_STAGE_COMPLETED, CRUSHING, batch_id, 0).type == ACTION_NONE);
    }
    CHECK(14, s.timer_count == 0 && s.timer_capacity == 8);
    system_state_destroy(&s);

    /* Different limits: Crushing 5 s, Pressing 20 s, both 10 s old */
    CHECK(14, system_state_init(&s) == 0);
    s.stage_timeout[CRUSHING] = 5;
    s.stage_timeout[PRESSING] = 20;
    decide(&s, MSG_STAGE_STARTED, PRESSING, 2, 0);
    ago(&s.timers[timer_of(&s, PRESSING, 2)].started_at, 10);
    CHECK(14, supervisor_check_timeouts(&s, 100).type == ACTION_NONE);
    decide(&s, MSG_STAGE_STARTED, CRUSHING, 1, 0);
    ago(&s.timers[timer_of(&s, CRUSHING, 1)].started_at, 10);
    a = supervisor_check_timeouts(&s, 100);
    CHECK(14, a.type == ACTION_EMERGENCY_STOP && a.target == CRUSHING);
    system_state_destroy(&s);

    /* Pressing alone: 10 s fine, 21 s overdue */
    CHECK(14, system_state_init(&s) == 0);
    s.stage_timeout[PRESSING] = 20;
    decide(&s, MSG_STAGE_STARTED, PRESSING, 2, 0);
    ago(&s.timers[0].started_at, 10);
    CHECK(14, supervisor_check_timeouts(&s, 5).type == ACTION_NONE); /* per-stage wins */
    ago(&s.timers[0].started_at, 11);
    CHECK(14, supervisor_check_timeouts(&s, 5).type == ACTION_EMERGENCY_STOP);
    system_state_destroy(&s);

    /* No timeout while paused, however long */
    CHECK(14, system_state_init(&s) == 0);
    s.stage_timeout[CLEANING] = 10;
    decide(&s, MSG_STAGE_STARTED, CLEANING, 1, 0);
    CHECK(14, decide(&s, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0).type == ACTION_PAUSE_STAGE);
    ago(&s.timers[0].started_at, 100);
    CHECK(14, supervisor_check_timeouts(&s, 10).type == ACTION_NONE);
    system_state_destroy(&s);

    /* One pause: 56 s total, 50 s paused -> 6 s active (limit 10) */
    CHECK(14, system_state_init(&s) == 0);
    s.stage_timeout[CLEANING] = 10;
    decide(&s, MSG_STAGE_STARTED, CLEANING, 1, 0);
    t = timer_of(&s, CLEANING, 1);
    decide(&s, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0);
    ago(&s.timers[t].started_at, 56);           /* started 56 s ago ...   */
    ago(&s.paused_since[CLEANING], 50);         /* ... paused for last 50 */
    CHECK(14, decide(&s, MSG_CONVEYOR_STARTED, RECEPTION, 0, 0).type == ACTION_RESUME_STAGE);
    CHECK(14, s.timers[t].paused_seconds > 49.9 && s.timers[t].paused_seconds < 50.1);
    CHECK(14, supervisor_check_timeouts(&s, 10).type == ACTION_NONE);
    ago(&s.timers[t].started_at, 5);            /* 11 s active now */
    a = supervisor_check_timeouts(&s, 10);
    CHECK(14, a.type == ACTION_EMERGENCY_STOP && a.target == CLEANING);
    system_state_destroy(&s);

    /* Two pause cycles: 60 s + 30 s paused, 9 s active, then 11 s */
    CHECK(14, system_state_init(&s) == 0);
    s.stage_timeout[CLEANING] = 10;
    decide(&s, MSG_STAGE_STARTED, CLEANING, 1, 0);
    t = timer_of(&s, CLEANING, 1);
    decide(&s, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0);     /* pause 1 */
    ago(&s.timers[t].started_at, 64);
    ago(&s.paused_since[CLEANING], 60);
    decide(&s, MSG_CONVEYOR_STARTED, RECEPTION, 0, 0);     /* 4 s active */
    ago(&s.timers[t].started_at, 5);                        /* +5 s active = 9 */
    decide(&s, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0);     /* pause 2 */
    decide(&s, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0);     /* repeat: ignored */
    ago(&s.timers[t].started_at, 30);
    ago(&s.paused_since[CLEANING], 30);
    decide(&s, MSG_CONVEYOR_STARTED, RECEPTION, 0, 0);
    CHECK(14, s.timers[t].paused_seconds > 89.9 && s.timers[t].paused_seconds < 90.1);
    CHECK(14, supervisor_check_timeouts(&s, 10).type == ACTION_NONE);
    ago(&s.timers[t].started_at, 2);
    CHECK(14, supervisor_check_timeouts(&s, 10).type == ACTION_EMERGENCY_STOP);
    system_state_destroy(&s);

    /* A batch started during the pause only loses the time after its start */
    CHECK(14, system_state_init(&s) == 0);
    s.stage_timeout[CLEANING] = 10;
    decide(&s, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0);
    ago(&s.paused_since[CLEANING], 40);
    decide(&s, MSG_STAGE_STARTED, CLEANING, 7, 0);
    t = timer_of(&s, CLEANING, 7);
    ago(&s.timers[t].started_at, 3);                        /* started 3 s ago */
    decide(&s, MSG_CONVEYOR_STARTED, RECEPTION, 0, 0);
    CHECK(14, s.timers[t].paused_seconds > 2.9 && s.timers[t].paused_seconds < 3.1);
    system_state_destroy(&s);

    /* End of input resumes a paused Cleaning: its pause ends too */
    CHECK(14, system_state_init(&s) == 0);
    decide(&s, MSG_BATCH_RECEIVED, RECEPTION, 1, 0);
    decide(&s, MSG_STAGE_STARTED, CLEANING, 1, 0);
    decide(&s, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0);
    CHECK(14, decide(&s, MSG_END_OF_INPUT, RECEPTION, 0, 1).type == ACTION_RESUME_STAGE);
    CHECK(14, s.stage_paused[CLEANING] == 0);
    CHECK(14, decide(&s, MSG_CONVEYOR_STOPPED, RECEPTION, 0, 0).type == ACTION_NONE);
    CHECK(14, s.stage_paused[CLEANING] == 0);
    system_state_destroy(&s);
    return 0;
}

int main(void)
{
    int r;

    signal(SIGPIPE, SIG_IGN);

    if ((r = test_normal_completion()) != 0)    return r;
    if ((r = test_premature_completion()) != 0) return r;
    if ((r = test_batch_pattern()) != 0)        return r;
    if ((r = test_sensor_snapshot()) != 0)      return r;
    if ((r = test_report_before_exit()) != 0)   return r;
    if ((r = test_worker_exit_decisions()) != 0) return r;
    if ((r = test_end_of_input_count()) != 0)   return r;
    if ((r = test_stage_timeouts()) != 0)       return r;
    return test_batch_atomic();
}
