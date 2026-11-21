/*
 * test_supervisor.c - TEST ONLY: Component 5 event-loop and Component 6
 * shutdown scenarios.
 *
 * Each scenario runs a whole Supervisor (supervisor_run + supervisor_finish)
 * in its own forked process with pipeline mocks, then checks the loop
 * result, the exit code from supervisor_finish(), the event log, and that
 * no child and no descriptor was left behind.
 *
 * Exit code: 0 = all scenarios passed, otherwise the failed scenario:
 *   1 normal run            2 window close (drain)   3 worker crash
 *   4 Ctrl+C (drain)        5 viewer start fails     6 viewer crash
 *   7 end-of-input mismatch 8 Ctrl+C mid-production drains accepted batches
 *   9 second Ctrl+C forces  10 stuck worker -> SIGTERM
 *  11 worker ignoring SIGTERM -> SIGKILL
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "supervisor.h"
#include "mock_workers.h"

#define CHECK(num, cond) \
    do { if (!(cond)) { fprintf(stderr, "test_supervisor: scenario %d failed (line %d)\n", num, __LINE__); return num; } } while (0)

static char scenario_log[] = "/tmp/olive_test_events.XXXXXX";
#define LEFTOVER  100                   /* a child was still there after cleanup */
#define FD_LEAK   101                   /* a descriptor was still open           */

static int finish_code;                 /* supervisor_finish() result of the run */

/* 1 if any descriptor above stderr is still open */
static int fds_left_open(void)
{
    int fd;

    for (fd = 3; fd < 64; fd++)
        if (fcntl(fd, F_GETFD) != -1)
            return 1;
    return 0;
}

/* Run one Supervisor process. Returns its LoopResult (or LEFTOVER, FD_LEAK,
 * 200+signal) and stores supervisor_finish()'s exit code in finish_code.
 * sigint_ms / second_ms: send Ctrl+C after that many ms (0 = never). */
static int run_scenario(int mode, int sigint_ms, int second_ms)
{
    pid_t pid;
    int status, code;

    pid = fork();
    if (pid == 0) {                     /* the Supervisor under test */
        Config cfg;
        LoopResult r;
        int fin;

        mock_mode = mode;
        if (config_load("config/machine.txt", &cfg) == -1)
            _exit(99);
        alarm(30);                      /* guard: everything must end */
        r = supervisor_run(&cfg, scenario_log);
        fin = supervisor_finish(r);
        if (!(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD))
            _exit(LEFTOVER);
        if (fds_left_open())
            _exit(FD_LEAK);
        _exit(r + 10 * fin);
    }

    if (sigint_ms > 0) {
        usleep(sigint_ms * 1000);
        kill(pid, SIGINT);              /* like Ctrl+C, Supervisor only */
    }
    if (second_ms > 0) {
        usleep(second_ms * 1000);
        kill(pid, SIGINT);
    }
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status))
        return 200 + WTERMSIG(status);
    code = WEXITSTATUS(status);
    if (code >= LEFTOVER)
        return code;
    finish_code = code / 10;
    return code % 10;
}

/* Line number of the first log line containing a (and b, if given); 0 = none */
static int log_line(const char *a, const char *b)
{
    FILE *f = fopen(scenario_log, "r");
    char line[256];
    int n = 0;

    if (f == NULL)
        return 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        n++;
        if (strstr(line, a) && (b == NULL || strstr(line, b))) {
            fclose(f);
            return n;
        }
    }
    fclose(f);
    return 0;
}

/* Number of log lines containing a */
static int log_count(const char *a)
{
    FILE *f = fopen(scenario_log, "r");
    char line[256];
    int n = 0;

    if (f == NULL)
        return 0;
    while (fgets(line, sizeof(line), f) != NULL)
        if (strstr(line, a))
            n++;
    fclose(f);
    return n;
}

/* Value of "count=N" in Reception's END_OF_INPUT line, or -1 */
static int eoi_count(void)
{
    FILE *f = fopen(scenario_log, "r");
    char line[256], *p;
    int n = -1;

    if (f == NULL)
        return -1;
    while (fgets(line, sizeof(line), f) != NULL)
        if (strstr(line, "[RECEPTION] [END_OF_INPUT]") && (p = strstr(line, "count=")) != NULL)
            n = atoi(p + 6);
    fclose(f);
    return n;
}

static int test_logging(void)
{
    char directory[] = "/tmp/olive-log.XXXXXX";
    char log_dir[128], log_path[128], invalid_path[128];
    struct stat info;
    int status;

    CHECK(25, mkdtemp(directory) != NULL);
    snprintf(log_dir, sizeof(log_dir), "%s/logs", directory);
    snprintf(log_path, sizeof(log_path), "%s/logs/events.log", directory);
    snprintf(invalid_path, sizeof(invalid_path), "%s/logs/events.log/invalid", directory);
    CHECK(25, log_open(log_path) == 0);
    log_event("TEST", "OPENED", "-");
    CHECK(25, log_close() == 0);
    CHECK(25, stat(log_path, &info) == 0 && info.st_size > 0);
    CHECK(25, log_open(log_dir) == -1);
    CHECK(25, log_open(invalid_path) == -1);

    pid_t child = fork();
    CHECK(25, child >= 0);
    if (child == 0) {
        struct rlimit limit = { .rlim_cur = 0, .rlim_max = 0 };
        if (signal(SIGXFSZ, SIG_IGN) == SIG_ERR ||
            setrlimit(RLIMIT_FSIZE, &limit) == -1 || log_open(log_path) == -1)
            _exit(2);
        log_event("TEST", "WRITE_FAILURE", "-");
        _exit(log_close() == -1 ? 0 : 1);
    }
    CHECK(25, waitpid(child, &status, 0) == child);
    CHECK(25, WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(25, unlink(log_path) == 0 && rmdir(log_dir) == 0 && rmdir(directory) == 0);
    return 0;
}

int main(void)
{
    char text[64];
    int r, n;
    int log_fd = mkstemp(scenario_log);

    CHECK(1, log_fd >= 0);
    CHECK(1, close(log_fd) == 0);

    /* 1: normal run: all finish by themselves, no SIGTERM/SIGKILL, exit 0 */
    r = run_scenario(MOCK_PIPELINE, 0, 0);
    CHECK(1, r == LOOP_PRODUCTION_DONE && finish_code == 0);
    CHECK(1, log_line("[BATCH_RECEIVED]", NULL) > log_line("[RELEASE]", NULL));
    CHECK(1, log_line("[PRESSING] [STAGE_COMPLETED]", "batch=5") > 0);
    CHECK(1, log_line("[QUALITY_CONTROL] [CMD_SHUTDOWN]", "sent") > 0);
    CHECK(1, log_line("[VIEWER] [EXITED]", "exit=0") > 0);
    CHECK(1, log_line("[SIGTERM]", NULL) == 0 && log_line("[SIGKILL]", NULL) == 0);
    CHECK(1, log_line("EMERGENCY", NULL) == 0);
    CHECK(1, log_line("[SHUTDOWN_COMPLETE]", "pre_close_status=0") > 0);
    CHECK(1, log_count("] [EXITED]") == NUM_WORKERS + 1);  /* every exit logged */

    /* 2: window close -> graceful drain (nothing in flight) -> completes */
    r = run_scenario(MOCK_PIPE_CLOSE, 0, 0);
    CHECK(2, r == LOOP_PRODUCTION_DONE && finish_code == 0);
    CHECK(2, log_line("[DRAIN_STARTED]", "window close") > 0);
    CHECK(2, log_line("[RECEPTION] [CMD_SHUTDOWN]", "sent") > 0);
    CHECK(2, log_line("[SIGKILL]", NULL) == 0);

    /* 3: Washing crashes -> emergency, exit code 1 */
    r = run_scenario(MOCK_PIPE_CRASH, 0, 0);
    CHECK(3, r == LOOP_EMERGENCY && finish_code == 1);
    CHECK(3, log_line("[EMERGENCY_STOP]", NULL) > 0);
    CHECK(3, log_line("[CMD_STOP]", "sent") > 0);
    CHECK(3, log_line("[SHUTDOWN_COMPLETE]", "pre_close_status=1") > 0);

    /* 4: Ctrl+C while idle after release -> drain -> completes, exit 0 */
    r = run_scenario(MOCK_PIPE_HOLD, 1000, 0);
    CHECK(4, r == LOOP_PRODUCTION_DONE && finish_code == 0);
    CHECK(4, log_line("[DRAIN_STARTED]", "Ctrl+C") > 0);
    CHECK(4, log_line("[RECEPTION] [END_OF_INPUT]", "count=0") > 0);

    /* 5: viewer fails before 'R' -> startup rollback, exit 1 */
    r = run_scenario(MOCK_PIPE_NOVIEW, 0, 0);
    CHECK(5, r == LOOP_STARTUP_FAILED && finish_code == 1);
    CHECK(5, log_line("[RELEASE]", NULL) == 0 && log_line("[BATCH_RECEIVED]", NULL) == 0);

    /* 6: viewer crashes after start -> production still completes, exit 0 */
    r = run_scenario(MOCK_PIPE_VIEWCRASH, 0, 0);
    CHECK(6, r == LOOP_PRODUCTION_DONE && finish_code == 0);
    CHECK(6, log_line("[VIEWER] [EXITED]", "signal=11") > 0);

    /* 7: wrong END_OF_INPUT count -> emergency, exit 1 */
    r = run_scenario(MOCK_PIPE_MISMATCH, 0, 0);
    CHECK(7, r == LOOP_EMERGENCY && finish_code == 1);
    CHECK(7, log_line("[EMERGENCY_STOP]", "target=RECEPTION") > 0);

    /* 8: Ctrl+C mid-production: no new batch, accepted ones all complete */
    r = run_scenario(MOCK_PIPE_SLOW, 1000, 0);
    CHECK(8, r == LOOP_PRODUCTION_DONE && finish_code == 0);
    n = eoi_count();
    CHECK(8, n > 0 && n < MOCK_SLOW_BATCHES);             /* stopped early */
    CHECK(8, log_count("[BATCH_RECEIVED]") == n);          /* nothing after */
    snprintf(text, sizeof(text), "batch=%d ", n);
    CHECK(8, log_line("[PRESSING] [STAGE_COMPLETED]", text) > 0);  /* last one done */
    CHECK(8, log_line("[SIGTERM]", NULL) == 0 && log_line("[SIGKILL]", NULL) == 0);

    /* 9: second Ctrl+C during the drain -> forced stop, exit 1 */
    r = run_scenario(MOCK_PIPE_SLOW, 1000, 200);
    CHECK(9, r == LOOP_USER_SHUTDOWN && finish_code == 1);
    CHECK(9, log_line("[DRAIN_STARTED]", NULL) > 0 && log_line("[FORCED_STOP]", NULL) > 0);
    CHECK(9, log_line("[CMD_STOP]", "sent") > 0);

    /* 10: Crushing ignores CMD_STOP -> SIGTERM ends it; reaped Reception is
     *     never signalled */
    r = run_scenario(MOCK_PIPE_STUCK, 0, 0);
    CHECK(10, r == LOOP_EMERGENCY && finish_code == 1);
    CHECK(10, log_line("[CRUSHING] [SIGTERM]", NULL) > 0);
    CHECK(10, log_line("[CRUSHING] [SIGKILL]", NULL) == 0);
    CHECK(10, log_line("[CRUSHING] [EXITED]", "signal=15") > 0);
    CHECK(10, log_line("[RECEPTION] [SIGTERM]", NULL) == 0);

    /* 11: Crushing also ignores SIGTERM -> SIGKILL, everything reaped */
    r = run_scenario(MOCK_PIPE_STUBBORN, 0, 0);
    CHECK(11, r == LOOP_EMERGENCY && finish_code == 1);
    CHECK(11, log_line("[CRUSHING] [SIGTERM]", NULL) > 0);
    CHECK(11, log_line("[CRUSHING] [SIGKILL]", NULL) > 0);
    CHECK(11, log_line("[CRUSHING] [EXITED]", "signal=9") > 0);
    CHECK(11, log_line("[SHUTDOWN_COMPLETE]", NULL) > 0);

    /* Batch accounting succeeds even though the last stage fails its lifecycle. */
    for (int mode = MOCK_PIPE_LATE_NONZERO; mode <= MOCK_PIPE_NO_FINISH; mode++) {
        r = run_scenario(mode, 0, 0);
        CHECK(mode, r == LOOP_PRODUCTION_DONE && finish_code == 1);
        CHECK(mode, log_line("[PRESSING] [INVALID_COMPLETION]", NULL) > 0);
    }

    r = run_scenario(MOCK_PIPE_PRE_READY, 0, 0);
    CHECK(19, r == LOOP_PRODUCTION_DONE && finish_code == 0);
    CHECK(19, log_count("[PRE_RELEASE_REPORT]") == 2);
    CHECK(19, log_line("[PAUSE_STAGE]", NULL) == 0);

    r = run_scenario(MOCK_PIPE_FLOOD, 0, 0);
    CHECK(20, r == LOOP_PRODUCTION_DONE && finish_code == 0);
    CHECK(20, log_count("] [EXITED]") == NUM_WORKERS + 1);

    r = run_scenario(MOCK_PIPE_FORCED_FINAL, 0, 0);
    CHECK(21, finish_code == 1);
    CHECK(21, log_line("[FORCED_STOP]", NULL) > 0);

    r = run_scenario(MOCK_PIPE_PAUSED_STOP, 0, 0);
    CHECK(22, r == LOOP_EMERGENCY && finish_code == 1);
    CHECK(22, log_line("[CLEANING] [CMD_STOP]", "sent") > 0);
    CHECK(22, log_line("[CLEANING] [EXITED]", "exit=0") > 0);

    r = run_scenario(MOCK_PIPE_RAPID_CONTROL, 0, 0);
    CHECK(23, r == LOOP_EMERGENCY && finish_code == 1);
    CHECK(23, log_line("[PAUSE_STAGE]", "target=CLEANING") > 0);
    CHECK(23, log_line("[RESUME_STAGE]", "target=CLEANING") > 0);

    r = run_scenario(MOCK_PIPE_CLOSED_QC, 0, 0);
    CHECK(24, r == LOOP_PRODUCTION_DONE && finish_code == 1);
    CHECK(24, log_line("[QUALITY_CONTROL] [CMD_SHUTDOWN]", "worker gone") > 0);

    CHECK(25, test_logging() == 0);

    r = run_scenario(MOCK_PIPE_FLOOD_STOP, 0, 0);
    CHECK(26, r == LOOP_EMERGENCY && finish_code == 1);
    CHECK(26, log_line("[QUALITY_CONTROL] [SIGTERM]", NULL) > 0);
    CHECK(26, log_line("[QUALITY_CONTROL] [EXITED]", "signal=15") > 0);

    r = run_scenario(MOCK_WRONG_IDS, 0, 0);
    CHECK(27, r == LOOP_EMERGENCY && finish_code == 1);
    for (int mode = MOCK_CONFLICTING_EOI; mode <= MOCK_WRONG_EOI_SOURCE; mode++) {
        r = run_scenario(mode, 0, 0);
        CHECK(mode, r == LOOP_PRODUCTION_DONE);
        CHECK(mode, finish_code == (mode != MOCK_DUPLICATE_EOI));
    }

    for (int mode = MOCK_QC_NO_ACK; mode <= MOCK_QC_LATE_CRASH; mode++) {
        r = run_scenario(mode, 0, 0);
        CHECK(mode, r == LOOP_PRODUCTION_DONE);
        CHECK(mode, finish_code == (mode != MOCK_QC_DUPLICATE_ACK));
    }
    r = run_scenario(MOCK_QC_PREMATURE, 0, 0);
    CHECK(35, finish_code == 1);

    unlink(scenario_log);
    return 0;
}
