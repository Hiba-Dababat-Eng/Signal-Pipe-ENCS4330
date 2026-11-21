/*
 * test_ipc.c - TEST ONLY: Component 4 transport tests.
 *
 * Most checks use a private pipe() inside this one process (like pipe1.c),
 * so partial reads, invalid data, EOF and full pipes can be produced on
 * purpose. The last test runs the real 8 children with MOCK_TRANSPORT.
 *
 * Exit code: 0 = all checks passed, otherwise the number of the failed
 * check (numbering follows the Component 4 test list):
 *   2/3 several workers, no interleaving    4 partial read rebuilt
 *   5 invalid fields detected               6 command reaches its worker
 *   7 full command pipe never blocks        8 EINTR / EOF / broken pipe
 *   9 Batch through a stage pipe           10 snapshot sent and received
 *  11 slow viewer never blocks             12 close request received
 *  13 viewer EOF is not a close request    14 Components 1-3 still work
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
#include "mock_workers.h"

#define CHECK(num, cond) \
    do { if (!(cond)) { fprintf(stderr, "test_ipc: check %d failed (line %d)\n", num, __LINE__); return num; } } while (0)

/* pipe() with the requested ends nonblocking, like ipc_create_pipes() does */
static void make_pipe(int p[2], int nonblock_read, int nonblock_write)
{
    if (pipe(p) == -1)
        perror("pipe");
    if (nonblock_read)
        fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
    if (nonblock_write)
        fcntl(p[1], F_SETFL, fcntl(p[1], F_GETFL) | O_NONBLOCK);
}

static int test_reports(void)
{
    int p[2];
    Message m, out;
    size_t queued;
    char *bytes = (char *) &m;

    make_pipe(p, 1, 0);                 /* Supervisor's reader is nonblocking */

    memset(&m, 0, sizeof(m));
    m.type = MSG_STAGE_COMPLETED;
    m.source = WASHING;
    m.batch_id = 3;
    m.quantity = 12.5f;

    CHECK(4, ipc_recv_report(p[0], &out) == IPC_NONE);     /* empty: returns at once */
    CHECK(4, write(p[1], bytes, 10) == 10);                /* first part only */
    CHECK(4, ipc_recv_report(p[0], &out) == IPC_NONE);
    CHECK(4, ipc_count_queued_reports(p[0], &queued) == 0 && queued == 0);
    CHECK(4, write(p[1], bytes + 10, sizeof(m) - 10) == (ssize_t) (sizeof(m) - 10));
    CHECK(4, write(p[1], bytes, 5) == 5);
    CHECK(4, ipc_count_queued_reports(p[0], &queued) == 0 && queued == 1);
    CHECK(4, ipc_recv_report(p[0], &out) == IPC_OK);
    CHECK(4, out.type == MSG_STAGE_COMPLETED && out.source == WASHING &&
             out.batch_id == 3 && out.quantity == 12.5f);

    CHECK(4, ipc_count_queued_reports(p[0], &queued) == 0 && queued == 0);
    CHECK(4, write(p[1], bytes + 5, sizeof(m) - 5) == (ssize_t) (sizeof(m) - 5));
    CHECK(4, ipc_recv_report(p[0], &out) == IPC_OK);

    m.type = (MessageType) 99;                              /* unknown type */
    ipc_send_report(p[1], &m);
    CHECK(5, ipc_recv_report(p[0], &out) == IPC_INVALID && out.type == (MessageType) 99);

    m.type = MSG_STAGE_STARTED;                             /* not a worker */
    m.source = SUPERVISOR;
    ipc_send_report(p[1], &m);
    CHECK(5, ipc_recv_report(p[0], &out) == IPC_INVALID);

    m.type = MSG_SENSOR_UPDATE;                             /* bad section */
    m.source = QUALITY_CONTROL;
    m.section = (ProcessType) 7;
    ipc_send_report(p[1], &m);
    CHECK(5, ipc_recv_report(p[0], &out) == IPC_INVALID);

    m.section = WASHING;                                    /* now valid */
    m.level = LEVEL_WARNING;
    ipc_send_report(p[1], &m);
    CHECK(5, ipc_recv_report(p[0], &out) == IPC_OK);

    m.type = MSG_WORKER_READY;                              /* N1 */
    ipc_send_report(p[1], &m);
    CHECK(5, ipc_recv_report(p[0], &out) == IPC_OK);

    /* A report cut off by EOF: first the 5 bytes (incomplete), then the
     * EOF in the middle of the report is an error, then plain EOF */
    CHECK(8, write(p[1], bytes, 5) == 5);
    close(p[1]);
    CHECK(8, ipc_recv_report(p[0], &out) == IPC_NONE);
    CHECK(8, ipc_recv_report(p[0], &out) == IPC_ERROR);
    CHECK(8, ipc_recv_report(p[0], &out) == IPC_EOF);
    close(p[0]);

    /* Supervisor gone: the worker gets EPIPE, not a SIGPIPE death */
    make_pipe(p, 0, 0);
    close(p[0]);
    CHECK(8, ipc_send_report(p[1], &m) == IPC_EOF);
    close(p[1]);
    return 0;
}

static int test_commands(void)
{
    int p[2];
    int k, r, bad = 9;
    CommandType c;

    make_pipe(p, 1, 1);                 /* both ends nonblocking, as configured */

    CHECK(6, ipc_send_command(-1, CMD_SHUTDOWN) == IPC_ERROR && errno == EBADF);
    CHECK(6, ipc_recv_command(p[0], &c) == IPC_NONE);      /* nothing pending */
    CHECK(6, ipc_send_command(p[1], CMD_SHUTDOWN) == IPC_OK);
    CHECK(6, ipc_recv_command(p[0], &c) == IPC_OK && c == CMD_SHUTDOWN);
    CHECK(6, ipc_send_command(p[1], CMD_SHUTDOWN) == IPC_OK); /* repeats are sent (D4) */
    CHECK(6, ipc_recv_command(p[0], &c) == IPC_OK && c == CMD_SHUTDOWN);
    CHECK(6, ipc_send_command(p[1], (CommandType) bad) == IPC_ERROR);
    CHECK(6, write(p[1], &bad, sizeof(bad)) == sizeof(bad));
    CHECK(6, ipc_recv_command(p[0], &c) == IPC_INVALID);

    /* Worker never reads: the pipe fills up, sending must not block */
    alarm(5);
    for (k = 0; (r = ipc_send_command(p[1], CMD_STOP)) == IPC_OK; k++)
        ;
    alarm(0);
    CHECK(7, r == IPC_NONE && k > 0);

    close(p[0]);                        /* worker gone */
    CHECK(8, ipc_send_command(p[1], CMD_STOP) == IPC_EOF);
    close(p[1]);

    make_pipe(p, 1, 1);                 /* Supervisor gone */
    close(p[1]);
    CHECK(8, ipc_recv_command(p[0], &c) == IPC_EOF);
    close(p[0]);
    return 0;
}

static volatile sig_atomic_t alarm_seen = 0;
static void catch_alarm(int sig) { (void) sig; alarm_seen = 1; }

static int test_batches(void)
{
    int p[2];
    Batch b, out;
    pid_t pid;
    struct sigaction sa;

    memset(&b, 0, sizeof(b));
    b.batch_id = 7;
    b.original_quantity = 100.0f;
    b.current_quantity = 95.5f;
    b.current_stage = CRUSHING;
    b.status = MS_RUNNING;

    make_pipe(p, 0, 0);                 /* private pipe to exercise a blocking reader */
    CHECK(9, ipc_send_batch(p[1], &b) == IPC_OK);
    CHECK(9, ipc_recv_batch(p[0], &out) == IPC_OK);
    CHECK(9, out.batch_id == 7 && out.current_quantity == 95.5f &&
             out.current_stage == CRUSHING && out.status == MS_RUNNING);

    CHECK(8, write(p[1], &b, 3) == 3);  /* batch cut off by EOF */
    close(p[1]);
    CHECK(8, ipc_recv_batch(p[0], &out) == IPC_ERROR);
    CHECK(8, ipc_recv_batch(p[0], &out) == IPC_EOF);
    close(p[0]);

    make_pipe(p, 0, 0);                 /* next stage gone */
    close(p[0]);
    CHECK(8, ipc_send_batch(p[1], &b) == IPC_EOF);
    close(p[1]);

    /* EINTR: a signal interrupts the blocking read, the read is retried */
    sa.sa_handler = catch_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;                    /* no SA_RESTART */
    sigaction(SIGALRM, &sa, NULL);

    make_pipe(p, 0, 0);
    pid = fork();
    if (pid == 0) {                     /* writer child, like pipe1.c */
        close(p[0]);
        sleep(2);
        _exit(ipc_send_batch(p[1], &b) == IPC_OK ? 0 : 1);
    }
    close(p[1]);
    alarm(1);                           /* arrives while we are blocked */
    CHECK(8, ipc_recv_batch(p[0], &out) == IPC_OK && out.batch_id == 7);
    CHECK(8, alarm_seen == 1);
    close(p[0]);
    waitpid(pid, NULL, 0);

    sa.sa_handler = SIG_DFL;            /* alarm() is a test guard again */
    sigaction(SIGALRM, &sa, NULL);
    return 0;
}

static int test_qc_commands(void)
{
    int pipe_fds[2];
    QcCommand command;
    make_pipe(pipe_fds, 1, 1);
    CHECK(6, ipc_send_qc_command(pipe_fds[1], CMD_SHUTDOWN, 42) == IPC_OK);
    CHECK(6, ipc_recv_qc_command(pipe_fds[0], &command) == IPC_OK &&
             command.type == CMD_SHUTDOWN && command.shutdown_token == 42);
    int result;
    while ((result = ipc_send_qc_command(pipe_fds[1], CMD_STOP, 0)) == IPC_OK)
        ;
    CHECK(7, result == IPC_NONE);
    close(pipe_fds[0]);
    CHECK(8, ipc_send_qc_command(pipe_fds[1], CMD_SHUTDOWN, 42) == IPC_EOF);
    close(pipe_fds[1]);
    return 0;
}

static int test_worker_backpressure(void)
{
    Batch batch = { .batch_id = 1 }, received;
    Message report = { .type = MSG_WARNING, .source = RECEPTION }, received_report;
    CommandType command;
    int batches = 0, reports = 0;

    CHECK(15, ipc_create_pipes() == 0);
    while (ipc_send_batch(stage_pipe[0][1], &batch) == IPC_OK)
        batches++;
    while (ipc_send_report(report_pipe[1], &report) == IPC_OK)
        reports++;
    CHECK(15, batches > 0 && reports > 0);

    batch.batch_id = 2;
    report.error_code = 2;
    CHECK(15, ipc_send_batch(stage_pipe[0][1], &batch) == IPC_NONE);
    CHECK(15, ipc_send_report(report_pipe[1], &report) == IPC_NONE);
    CHECK(15, ipc_send_command(cmd_pipe[RECEPTION][1], CMD_STOP) == IPC_OK);
    struct pollfd watched[] = {
        { .fd = stage_pipe[0][1], .events = POLLOUT },
        { .fd = report_pipe[1], .events = POLLOUT },
        { .fd = cmd_pipe[RECEPTION][0], .events = POLLIN }
    };
    CHECK(15, poll(watched, 3, 0) > 0 && (watched[2].revents & POLLIN));
    CHECK(15, ipc_recv_command(cmd_pipe[RECEPTION][0], &command) == IPC_OK &&
              command == CMD_STOP);

    /* Now verify the retained records can each be queued exactly once. */
    for (int i = 0; i < batches; i++)
        CHECK(15, ipc_recv_batch(stage_pipe[0][0], &received) == IPC_OK &&
                  received.batch_id == 1);
    for (int i = 0; i < reports; i++)
        CHECK(15, ipc_recv_report(report_pipe[0], &received_report) == IPC_OK &&
                  received_report.error_code == 0);
    CHECK(15, ipc_send_batch(stage_pipe[0][1], &batch) == IPC_OK);
    CHECK(15, ipc_send_report(report_pipe[1], &report) == IPC_OK);
    close(stage_pipe[0][1]);
    close(report_pipe[1]);
    stage_pipe[0][1] = report_pipe[1] = -1;
    CHECK(15, ipc_recv_batch(stage_pipe[0][0], &received) == IPC_OK &&
              received.batch_id == 2);
    CHECK(15, ipc_recv_report(report_pipe[0], &received_report) == IPC_OK &&
              received_report.error_code == 2);
    CHECK(15, ipc_recv_batch(stage_pipe[0][0], &received) == IPC_EOF);
    CHECK(15, ipc_recv_report(report_pipe[0], &received_report) == IPC_EOF);
    ipc_close_all();
    return 0;
}

static int test_snapshots(void)
{
    int p[2];
    int k, r;
    Snapshot s, latest;

    make_pipe(p, 1, 1);
    memset(&s, 0, sizeof(s));

    CHECK(10, ipc_recv_snapshot(p[0], &latest) == IPC_NONE);
    for (k = 1; k <= 3; k++) {
        s.injected = k;
        CHECK(10, ipc_send_snapshot(p[1], &s) == IPC_OK);
    }
    CHECK(10, ipc_recv_snapshot(p[0], &latest) == IPC_OK && latest.injected == 3);
    CHECK(10, ipc_recv_snapshot(p[0], &latest) == IPC_NONE);

    /* Viewer is slow: the pipe fills, sends are skipped, never blocked */
    alarm(5);
    for (k = 0; ; k++) {
        s.injected = 100 + k;
        if ((r = ipc_send_snapshot(p[1], &s)) != IPC_OK)
            break;
    }
    alarm(0);
    CHECK(11, r == IPC_NONE && k > 0);
    CHECK(11, ipc_recv_snapshot(p[0], &latest) == IPC_OK &&
              latest.injected == 100 + k - 1);   /* newest complete one */

    close(p[1]);                        /* Supervisor gone */
    CHECK(10, ipc_recv_snapshot(p[0], &latest) == IPC_EOF);
    close(p[0]);

    make_pipe(p, 1, 1);                 /* viewer gone */
    close(p[0]);
    CHECK(10, ipc_send_snapshot(p[1], &s) == IPC_EOF);
    close(p[1]);
    return 0;
}

static int test_close_request(void)
{
    int p[2];
    char msg;

    make_pipe(p, 1, 0);
    CHECK(12, ipc_recv_viewer_msg(p[0], &msg) == IPC_NONE);
    CHECK(12, ipc_send_viewer_ready(p[1]) == IPC_OK);
    CHECK(12, ipc_recv_viewer_msg(p[0], &msg) == IPC_OK && msg == VIEWER_READY);
    CHECK(12, ipc_send_close_request(p[1]) == IPC_OK);
    CHECK(12, ipc_recv_viewer_msg(p[0], &msg) == IPC_OK && msg == CLOSE_REQUEST);
    CHECK(12, write(p[1], "X", 1) == 1);
    CHECK(12, ipc_recv_viewer_msg(p[0], &msg) == IPC_INVALID);
    close(p[0]);
    close(p[1]);

    make_pipe(p, 1, 0);                 /* viewer exits without asking */
    close(p[1]);
    CHECK(13, ipc_recv_viewer_msg(p[0], &msg) == IPC_EOF);
    close(p[0]);
    return 0;
}

/* The real 9 processes: 7 workers report through the shared pipe, each
 * gets its own command, the viewer gets a snapshot and asks to close. */
static int test_processes(void)
{
    Message m;
    Snapshot s;
    struct pollfd p;
    int next[NUM_WORKERS] = {0};
    int ready[NUM_WORKERS] = {0};
    int total = 0, reaped = 0;
    int k, r;
    CommandType cmd;
    char vmsg;

    mock_mode = MOCK_TRANSPORT;
    alarm(15);
    const Config config = { .total_batches = 23, .batch_size = 55.5f,
                            .stage_timeout = { [WASHING] = 19 }, .temp_crit = 77.0f };

    CHECK(14, pm_start_children(&config) == 0);

    p.fd = report_pipe[0];
    p.events = POLLIN;
    while (total < NUM_WORKERS * (MOCK_REPORTS + 1)) {
        poll(&p, 1, 100);
        while ((r = ipc_recv_report(report_pipe[0], &m)) == IPC_OK) {
            total++;
            if (m.type == MSG_WORKER_READY) {
                CHECK(2, !ready[m.source] && next[m.source] == 0);
                ready[m.source] = 1;
            } else {
                /* each worker's reports arrive whole and in its own order */
                CHECK(3, m.type == MSG_STAGE_STARTED && ready[m.source] &&
                         m.batch_id == next[m.source]);
                next[m.source]++;
            }
        }
        CHECK(3, r == IPC_NONE);
    }
    for (k = 0; k < NUM_WORKERS; k++)
        CHECK(2, ready[k] && next[k] == MOCK_REPORTS);

    for (k = 0; k < NUM_WORKERS; k++) {
        cmd = (k % 2) ? CMD_STOP : CMD_SHUTDOWN;
        if (k == QUALITY_CONTROL) {
            CHECK(6, ipc_send_qc_command(cmd_pipe[k][1], cmd,
                                         cmd == CMD_SHUTDOWN ? 123 : 0) == IPC_OK);
        } else {
            CHECK(6, ipc_send_command(cmd_pipe[k][1], cmd) == IPC_OK);
        }
    }

    memset(&s, 0, sizeof(s));
    s.injected = 5;
    CHECK(10, ipc_send_snapshot(snapshot_pipe[1], &s) == IPC_OK);

    p.fd = close_pipe[0];
    while ((r = ipc_recv_viewer_msg(close_pipe[0], &vmsg)) == IPC_NONE)
        poll(&p, 1, 100);
    CHECK(12, r == IPC_OK && vmsg == CLOSE_REQUEST);

    close(snapshot_pipe[1]);            /* the viewer sees EOF and exits */
    snapshot_pipe[1] = -1;

    while (reaped < NUM_WORKERS + 1) {
        if (!child_exited)
            sleep(1);
        child_exited = 0;
        while (pm_reap_next() != NULL)
            reaped++;
        CHECK(14, errno == 0);
    }
    alarm(0);

    for (k = 0; k < NUM_WORKERS; k++) {
        cmd = (k % 2) ? CMD_STOP : CMD_SHUTDOWN;
        CHECK(6, WIFEXITED(workers[k].status) &&
                 WEXITSTATUS(workers[k].status) == MOCK_CMD_EXIT + (int) cmd);
    }
    CHECK(10, WIFEXITED(viewer.status) &&
              WEXITSTATUS(viewer.status) == MOCK_VIEW_EXIT + 5);

    /* All writers are gone now: report EOF, close-request EOF */
    CHECK(8, ipc_recv_report(report_pipe[0], &m) == IPC_EOF);
    CHECK(13, ipc_recv_viewer_msg(close_pipe[0], &vmsg) == IPC_EOF);

    ipc_close_all();
    return 0;
}

int main(void)
{
    int r;

    signal(SIGPIPE, SIG_IGN);           /* as the Supervisor and workers do */

    if ((r = test_reports()) != 0)       return r;
    if ((r = test_commands()) != 0)      return r;
    if ((r = test_batches()) != 0)       return r;
    if ((r = test_qc_commands()) != 0) return r;
    if ((r = test_worker_backpressure()) != 0) return r;
    if ((r = test_snapshots()) != 0)     return r;
    if ((r = test_close_request()) != 0) return r;
    return test_processes();
}
