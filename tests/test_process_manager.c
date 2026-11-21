/*
 * test_process_manager.c - TEST ONLY harness for Components 1-3.
 *
 * Usage:
 *   ./test_pm            children stay idle until Ctrl+C (SIGINT)
 *   ./test_pm return     children exit at once with code MOCK_EXIT_CODE
 *   ./test_pm eof        EOF propagation test
 *   ./test_pm lifecycle  SIGCHLD + pm_reap_next() + exit status test
 *   ./test_pm pause      SIGUSR1 / SIGUSR2 test on Cleaning
 *
 * Exit code: 0 = test passed, all children reaped, no descriptor left
 *            1 = startup failed and was cleaned up correctly
 *            2 = a child was left behind after cleanup
 *            3 = EOF test failed
 *            4 = a pipe descriptor was left open after cleanup
 *            5 = lifecycle test failed
 *            6 = Ctrl+C test failed (a child died from SIGINT)
 *            7 = pause test failed
 *   Killed by SIGALRM ("Alarm clock") = something never happened in time.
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

/* 1 if any descriptor above stderr is still open (all of ours are pipes) */
static int fds_left_open(void)
{
    int fd;

    for (fd = 3; fd < 64; fd++)
        if (fcntl(fd, F_GETFD) != -1)
            return 1;
    return 0;
}

/* 1 if the child exited normally with this exit code */
static int exited_with(ChildProc *c, int code)
{
    return WIFEXITED(c->status) && WEXITSTATUS(c->status) == code;
}

/* Wait for data or EOF with poll(), then read(). Retries when SIGCHLD
 * interrupts (no SA_RESTART) and when the nonblocking end has no data. */
static ssize_t read_retry(int fd, char *c)
{
    struct pollfd p;
    ssize_t n;

    p.fd = fd;
    p.events = POLLIN;
    do {
        poll(&p, 1, -1);
        n = read(fd, c, 1);
    } while (n == -1 && (errno == EINTR || errno == EAGAIN));
    return n;
}

static int run_eof_test(void)
{
    int k;
    char c;

    alarm(5);                           /* a missing EOF ends the test */

    for (k = 0; k < NUM_WORKERS; k++) {
        close(cmd_pipe[k][1]);
        cmd_pipe[k][1] = -1;
    }
    close(snapshot_pipe[1]);
    snapshot_pipe[1] = -1;

    if (read_retry(report_pipe[0], &c) != 0)
        return 3;
    if (read_retry(close_pipe[0], &c) != 0)
        return 3;

    alarm(0);

    if (pm_kill_and_reap_all() == -1)
        return 2;

    for (k = 0; k < NUM_WORKERS; k++)
        if (!exited_with(&workers[k], 0))
            return 3;
    if (!exited_with(&viewer, 0))
        return 3;

    return 0;
}

/* All 8 children exit at about the same time; every one must be reaped
 * through SIGCHLD + pm_reap_next() with the right status. */
static int run_lifecycle_test(void)
{
    int reaped = 0;
    int got_sigchld = 0;
    int k;

    alarm(5);

    while (reaped < NUM_WORKERS + 1) {
        if (!child_exited)
            sleep(1);                   /* SIGCHLD ends the sleep early */
        if (child_exited)
            got_sigchld = 1;
        child_exited = 0;
        while (pm_reap_next() != NULL)
            reaped++;
        if (errno != 0)                 /* NULL must mean "nothing to reap" */
            return 5;
    }

    alarm(0);

    if (!got_sigchld)
        return 5;

    for (k = 0; k < NUM_WORKERS; k++) {
        if (workers[k].state != PROC_REAPED || workers[k].exit_expected)
            return 5;
        if (k == CRUSHING) {
            if (!(WIFSIGNALED(workers[k].status) && WTERMSIG(workers[k].status) == SIGTERM))
                return 5;
        } else if (!exited_with(&workers[k], MOCK_EXIT_BASE + k)) {
            return 5;
        }
    }
    if (viewer.state != PROC_REAPED || !exited_with(&viewer, MOCK_VIEWER_EXIT))
        return 5;

    /* SIGPIPE is ignored: writing to a dead worker's command pipe gives EPIPE */
    if (write(cmd_pipe[RECEPTION][1], "x", 1) != -1 || errno != EPIPE)
        return 5;

    /* Nothing is left to reap (errno 0 = normal, not an error) */
    if (pm_reap_next() != NULL || errno != 0)
        return 5;

    /* The rollback must not signal or re-reap children already reaped:
     * kill_child() would have set exit_expected */
    if (pm_kill_and_reap_all() == -1)
        return 5;
    for (k = 0; k < NUM_WORKERS; k++)
        if (workers[k].exit_expected)
            return 5;
    if (viewer.exit_expected)
        return 5;

    return 0;
}

/* Ctrl+C reaches the whole process group: only the flag may change */
static int run_sigint_test(void)
{
    fprintf(stderr, "8 children running. Press Ctrl+C to clean up.\n");

    while (!shutdown_requested)
        sleep(1);

    if (pm_reap_next() != NULL)         /* a child died from SIGINT */
        return 6;

    return (pm_kill_and_reap_all() == -1) ? 2 : 0;
}

/* Pause then resume Cleaning; its mock exits 0 only if it saw both */
static int run_pause_test(void)
{
    pid_t cleaning = workers[CLEANING].pid;

    alarm(8);

    sleep(1);                           /* let the handlers be installed */
    if (kill(cleaning, SIGUSR1) == -1)
        return 7;
    sleep(2);
    if (kill(cleaning, SIGUSR2) == -1)
        return 7;

    while (workers[CLEANING].state != PROC_REAPED) {
        if (!child_exited)
            sleep(1);
        child_exited = 0;
        while (pm_reap_next() != NULL)
            ;
    }

    alarm(0);

    if (!exited_with(&workers[CLEANING], 0))
        return 7;

    return (pm_kill_and_reap_all() == -1) ? 2 : 0;
}

int main(int argc, char *argv[])
{
    int result = 0;

    if (argc > 1 && strcmp(argv[1], "return") == 0)
        mock_mode = MOCK_RETURN;
    if (argc > 1 && strcmp(argv[1], "eof") == 0)
        mock_mode = MOCK_EOF;
    if (argc > 1 && strcmp(argv[1], "lifecycle") == 0)
        mock_mode = MOCK_LIFECYCLE;
    if (argc > 1 && strcmp(argv[1], "pause") == 0)
        mock_mode = MOCK_PAUSE;
    const Config config = {0};

    if (pm_start_children(&config) == -1)
        return fds_left_open() ? 4 : 1;

    switch (mock_mode) {
    case MOCK_EOF:
        result = run_eof_test();
        break;
    case MOCK_LIFECYCLE:
        result = run_lifecycle_test();
        break;
    case MOCK_PAUSE:
        result = run_pause_test();
        break;
    case MOCK_IDLE:
        result = run_sigint_test();
        break;
    default:                            /* MOCK_RETURN */
        if (pm_kill_and_reap_all() == -1)
            result = 2;
    }

    ipc_close_all();

    /* Self-checks: no child of ours remains, no pipe descriptor remains */
    if (result == 0 && !(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD))
        result = 2;
    if (result == 0 && fds_left_open())
        result = 4;

    return result;
}
