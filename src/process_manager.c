/*
 * process_manager.c - Member 1: creating, signalling and reaping children.
 *
 *   - signal handlers and their installation (sigaction)
 *   - pm_start_children(): pipes, then fork() 7 workers + the viewer
 *   - pm_reap_next():      collect one finished child without blocking
 *   - pm_signal_all(), pm_kill_and_reap_all(): termination
 * The child table (workers[], viewer) is the only record of the children.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "process_manager.h"
#include "ipc.h"

ChildProc workers[NUM_WORKERS];
ChildProc viewer;

volatile sig_atomic_t shutdown_requested = 0;
volatile sig_atomic_t child_exited = 0;
volatile sig_atomic_t pause_requested = 0;

static const char *worker_name[NUM_WORKERS] = {
    "RECEPTION", "CLEANING", "WASHING", "CRUSHING",
    "MALAXATION", "PRESSING", "QUALITY_CONTROL"
};

/* ================================================================== */
/* Signal handlers                                                    */
/* ================================================================== */

/*
 * A handler can interrupt the program at ANY point, so it may only do
 * something tiny and safe: set a volatile sig_atomic_t flag. No printf,
 * no waitpid, no logging here; the normal code checks the flags.
 */

/* Supervisor, Ctrl+C: count requests (1 = drain, 2 = force stop; stays 2) */
static void catch_sigint(int signal_number)
{
    (void) signal_number;
    if (shutdown_requested < 2)
        shutdown_requested++;
}

/* Supervisor: a child has terminated, reap it later in the event loop */
static void catch_sigchld(int signal_number)
{
    (void) signal_number;
    child_exited = 1;
}

/* Worker: SIGUSR1 = pause, SIGUSR2 = resume */
static void catch_sigusr1(int signal_number)
{
    (void) signal_number;
    pause_requested = 1;
}

static void catch_sigusr2(int signal_number)
{
    (void) signal_number;
    pause_requested = 0;
}

/*
 * Install one handler (or SIG_IGN / SIG_DFL) with sigaction().
 * No SA_RESTART: a blocking call interrupted by a signal returns -1 with
 * errno EINTR, so the program notices the signal instead of sleeping on.
 * Returns 0, or -1 if sigaction() fails.
 */
static int set_signal(int signal_number, void (*handler)(int), int flags)
{
    struct sigaction action;

    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = flags;

    if (sigaction(signal_number, &action, NULL) == -1) {
        perror("sigaction");
        return -1;
    }
    return 0;
}

/*
 * Supervisor: Ctrl+C and child exits only set flags (SA_NOCLDSTOP: no
 * SIGCHLD when a child is merely stopped). SIGPIPE is ignored, so writing
 * to a pipe whose reader died returns EPIPE instead of killing us.
 */
static int setup_supervisor_signals(void)
{
    if (set_signal(SIGINT, catch_sigint, 0) == -1 ||
        set_signal(SIGCHLD, catch_sigchld, SA_NOCLDSTOP) == -1 ||
        set_signal(SIGPIPE, SIG_IGN, 0) == -1)
        return -1;
    return 0;
}

/*
 * Child, right after fork(): ignore Ctrl+C (the Supervisor coordinates
 * shutdown) and drop the inherited SIGCHLD handler. Workers also get the
 * pause/resume handlers. SIGPIPE stays ignored (inherited).
 */
static int setup_child_signals(int is_worker)
{
    if (set_signal(SIGINT, SIG_IGN, 0) == -1 ||
        set_signal(SIGCHLD, SIG_DFL, 0) == -1)
        return -1;

    if (is_worker &&
        (set_signal(SIGUSR1, catch_sigusr1, 0) == -1 ||
         set_signal(SIGUSR2, catch_sigusr2, 0) == -1))
        return -1;

    return 0;
}

/* ================================================================== */
/* Creating the children                                              */
/* ================================================================== */

static void reset_record(ChildProc *child, const char *name)
{
    child->name = name;
    child->pid = 0;
    child->state = PROC_NOT_STARTED;
    child->status = 0;
    child->exit_expected = 0;
}

/*
 * Runs in a new worker child and never returns. It sets up the child's
 * signals, keeps only its own pipe ends, then calls the stage function.
 * Arguments of every stage function: id, in_fd, out_fd, cmd_fd, report_fd
 * (-1 for a descriptor the stage does not have).
 * _exit() (not exit()) ends the child: it never returns into the parent's
 * fork loop and does not flush stdio buffers copied from the parent.
 */
static void run_worker_child(int worker, const Config *config)
{
    if (setup_child_signals(1) == -1)
        _exit(1);
    ipc_keep_worker_fds(worker);

    switch (worker) {
    case RECEPTION:
        /* Startup release: Reception starts paused and injects no batch
         * until the Supervisor sends SIGUSR2 (every child ready) */
        pause_requested = 1;
        _exit(reception_main(RECEPTION, -1, stage_pipe[RECEPTION][1],
                             cmd_pipe[RECEPTION][0], report_pipe[1], config));
    case CLEANING:
        _exit(cleaning_main(CLEANING, stage_pipe[RECEPTION][0], stage_pipe[CLEANING][1],
                            cmd_pipe[CLEANING][0], report_pipe[1], config));
    case WASHING:
        _exit(washing_main(WASHING, stage_pipe[CLEANING][0], stage_pipe[WASHING][1],
                           cmd_pipe[WASHING][0], report_pipe[1], config));
    case CRUSHING:
        _exit(crushing_main(CRUSHING, stage_pipe[WASHING][0], stage_pipe[CRUSHING][1],
                            cmd_pipe[CRUSHING][0], report_pipe[1], config));
    case MALAXATION:
        _exit(malaxation_main(MALAXATION, stage_pipe[CRUSHING][0], stage_pipe[MALAXATION][1],
                              cmd_pipe[MALAXATION][0], report_pipe[1], config));
    case PRESSING:
        _exit(pressing_main(PRESSING, stage_pipe[MALAXATION][0], -1,
                            cmd_pipe[PRESSING][0], report_pipe[1], config));
    case QUALITY_CONTROL:
        _exit(quality_control_main(QUALITY_CONTROL, -1, -1,
                                   cmd_pipe[QUALITY_CONTROL][0], report_pipe[1], config));
    default:
        _exit(1);                       /* impossible index */
    }
}

/* Runs in the new viewer child and never returns (see run_worker_child) */
static void run_viewer_child(void)
{
    if (setup_child_signals(0) == -1)
        _exit(1);
    ipc_keep_viewer_fds();
    _exit(viewer_main(snapshot_pipe[0], close_pipe[1]));
}

/* A fork() failed: kill and reap the children already created, close all
 * pipes. Always returns -1 (the startup failed). */
static int abort_startup(void)
{
    perror("fork");
    fprintf(stderr, "startup rollback: killing and reaping children already started\n");
    if (pm_kill_and_reap_all() == -1)
        fprintf(stderr, "startup rollback: could not reap every child\n");
    ipc_close_all();
    return -1;
}

int pm_start_children(const Config *config)
{
    int worker;
    pid_t pid;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        reset_record(&workers[worker], worker_name[worker]);
    reset_record(&viewer, "VIEWER");

    /* Handlers must exist before the first child can exit */
    if (setup_supervisor_signals() == -1)
        return -1;

    /* All 15 pipes must exist before the first fork(), so that every
     * child inherits the descriptors it needs */
    if (ipc_create_pipes() == -1)
        return -1;

    /* Empty stdio buffers, so children do not inherit and re-print them */
    fflush(NULL);

    /* --- the 7 production / QC workers (pattern of pipe1.c / pipe2.c) --- */
    for (worker = 0; worker < NUM_WORKERS; worker++) {
        pid = fork();

        switch (pid) {
        case -1:                        /* fork failed */
            return abort_startup();

        case 0:                         /* in the child */
            run_worker_child(worker, config);   /* never returns */
            break;

        default:                        /* in the parent */
            workers[worker].pid = pid;
            workers[worker].state = PROC_RUNNING;
        }
    }

    /* --- the OpenGL visualization child --- */
    pid = fork();

    switch (pid) {
    case -1:
        return abort_startup();

    case 0:
        run_viewer_child();             /* never returns */
        break;

    default:
        viewer.pid = pid;
        viewer.state = PROC_RUNNING;
    }

    /* Every child has its copies now: the Supervisor drops the ends it
     * does not use (needed for EOF to work) */
    ipc_keep_supervisor_fds();

    return 0;
}

/* ================================================================== */
/* Signalling and reaping the children                                */
/* ================================================================== */

/* Send signal_number to one running child. Returns 1 if a signal was sent.
 * Never signals a reaped child, PID 0 or -1 (only real fork() PIDs). */
static int kill_child(ChildProc *child, int signal_number)
{
    if (child->state != PROC_RUNNING || child->pid <= 0)
        return 0;

    child->exit_expected = 1;           /* we are terminating it on purpose */

    /* ESRCH means it is already gone: nothing to do */
    if (kill(child->pid, signal_number) == -1) {
        if (errno != ESRCH)
            perror("kill");
        return 0;
    }
    return 1;
}

int pm_signal_all(int signal_number)
{
    int worker, sent = 0;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        sent += kill_child(&workers[worker], signal_number);
    sent += kill_child(&viewer, signal_number);
    return sent;
}

/* Blocking waitpid() for one child, retried if a signal interrupts it.
 * Returns 0 if the child is reaped (now or earlier), -1 on an error. */
static int reap_child(ChildProc *child)
{
    pid_t wait_result;

    if (child->state != PROC_RUNNING)
        return 0;                       /* never started, or already reaped */

    do {
        wait_result = waitpid(child->pid, &child->status, 0);
    } while (wait_result == -1 && errno == EINTR);

    if (wait_result == child->pid) {
        child->state = PROC_REAPED;
        return 0;
    }

    /* The table says RUNNING but waitpid() failed. ECHILD here means the
     * child was collected somewhere else without updating the table: a
     * lifecycle inconsistency. Report it and leave the record unchanged. */
    fprintf(stderr, "waitpid %s (pid %d): %s\n",
            child->name, (int) child->pid, strerror(errno));
    return -1;
}

/* The record of the running child with this PID, or NULL */
static ChildProc *find_running_child(pid_t pid)
{
    int worker;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (workers[worker].state == PROC_RUNNING && workers[worker].pid == pid)
            return &workers[worker];
    if (viewer.state == PROC_RUNNING && viewer.pid == pid)
        return &viewer;
    return NULL;
}

/* waitpid() said ECHILD: we have no children left. That is normal unless
 * the table still shows a child as running; each such child is reported.
 * Returns 0 (consistent) or ECHILD (table disagrees). */
static int check_no_children_left(void)
{
    int worker;
    int error_code = 0;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (workers[worker].state == PROC_RUNNING) {
            fprintf(stderr, "waitpid: %s (pid %d) recorded as running but is not our child\n",
                    workers[worker].name, (int) workers[worker].pid);
            error_code = ECHILD;
        }
    if (viewer.state == PROC_RUNNING) {
        fprintf(stderr, "waitpid: VIEWER (pid %d) recorded as running but is not our child\n",
                (int) viewer.pid);
        error_code = ECHILD;
    }
    return error_code;
}

/*
 * Collect ONE terminated child without blocking. WNOHANG makes waitpid()
 * return 0 at once when no child has finished, so the event loop never
 * waits here. One SIGCHLD can stand for several exits, which is why the
 * caller loops until NULL.
 * Returns the updated record, or NULL with errno 0 (nothing to reap) or
 * errno != 0 (waitpid() error or table mismatch, already reported).
 */
ChildProc *pm_reap_next(void)
{
    pid_t pid;
    int status;
    int saved_errno;
    ChildProc *child;

    while (1) {
        do {
            pid = waitpid(-1, &status, WNOHANG);
        } while (pid == -1 && errno == EINTR);

        if (pid == 0) {
            errno = 0;                  /* children exist, none has exited */
            return NULL;
        }

        if (pid == -1) {
            if (errno != ECHILD) {
                saved_errno = errno;    /* perror() may change errno */
                perror("waitpid");
                errno = saved_errno;
                return NULL;
            }
            errno = check_no_children_left();
            return NULL;
        }

        child = find_running_child(pid);
        if (child != NULL) {
            child->status = status;
            child->state = PROC_REAPED;
            return child;
        }

        /* A child we never recorded: report it and keep reaping */
        fprintf(stderr, "waitpid: reaped unknown child pid %d\n", (int) pid);
    }
}

int pm_kill_and_reap_all(void)
{
    int worker;
    int result = 0;

    /* Send all the kills first so the children die in parallel ... */
    pm_signal_all(SIGKILL);

    /* ... then collect every one of them, so no zombie remains */
    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (reap_child(&workers[worker]) == -1)
            result = -1;
    if (reap_child(&viewer) == -1)
        result = -1;

    return result;
}
