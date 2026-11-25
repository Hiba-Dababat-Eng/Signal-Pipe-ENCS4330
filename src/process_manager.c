//process_manager.c: creating, signalling and reaping children.

#include <stdio.h>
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


//A handler can interrupt the program at any point, so it may only set a flag
volatile sig_atomic_t shutdown_requested = 0;   //counts supervisor Ctrl+C requests
volatile sig_atomic_t child_exited = 0;         //indicates that a child has finished
volatile sig_atomic_t pause_requested = 0;      //tells a worker to pause or resume

static const char *worker_name[NUM_WORKERS] = {
    "RECEPTION", "CLEANING", "WASHING", "CRUSHING",
    "MALAXATION", "PRESSING", "QUALITY_CONTROL"
};




//Supervisor, Ctrl+C: count requests (1 = drain, 2 = force stop; stays 2)
static void catch_sigint(int signal_number)
{
    (void) signal_number;
    if (shutdown_requested < 2)
        shutdown_requested++;
}

//Supervisor: a child has terminated, reap it later in the event loop
static void catch_sigchld(int signal_number)
{
    (void) signal_number;
    child_exited = 1;
}

//Worker: SIGUSR1 = pause, SIGUSR2 = resume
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

//Install a signal handler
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

/* The Supervisor handles Ctrl+C. Children inherit ignored SIGPIPE. */
static int setup_child_signals(int is_stage)
{
    if (set_signal(SIGINT, SIG_IGN, 0) == -1 ||
        set_signal(SIGCHLD, SIG_DFL, 0) == -1)
        return -1;

    if (is_stage &&
        (set_signal(SIGUSR1, catch_sigusr1, 0) == -1 ||
         set_signal(SIGUSR2, catch_sigusr2, 0) == -1))
        return -1;

    return 0;
}

//Creating Children

static void reset_record(ChildProc *child, const char *name)
{
    child->name = name;
    child->pid = 0;
    child->state = PROC_NOT_STARTED;
    child->status = 0;
}

static _Noreturn void run_worker_child(int worker, const Config *config)
{
    if (setup_child_signals(worker < NUM_STAGES) == -1)
        _exit(1);
    ipc_keep_worker_fds(worker);

    int cmd_fd = worker < NUM_STAGES ? cmd_pipe[worker][0] : -1;
    int report_fd = report_pipe[1];
    int sensor_fd = qc_sensor_pipe[1];

    switch (worker) {
    case RECEPTION:
        pause_requested = 1;  /* Wait for the Supervisor's startup release. */
        _exit(reception_main(RECEPTION, -1, stage_pipe[RECEPTION][1],
                             cmd_fd, report_fd, sensor_fd, config));
    case CLEANING:
        _exit(cleaning_main(CLEANING, stage_pipe[RECEPTION][0], stage_pipe[CLEANING][1],
                            cmd_fd, report_fd, sensor_fd, config));
    case WASHING:
        _exit(washing_main(WASHING, stage_pipe[CLEANING][0], stage_pipe[WASHING][1],
                           cmd_fd, report_fd, sensor_fd, config));
    case CRUSHING:
        _exit(crushing_main(CRUSHING, stage_pipe[WASHING][0], stage_pipe[CRUSHING][1],
                            cmd_fd, report_fd, sensor_fd, config));
    case MALAXATION:
        _exit(malaxation_main(MALAXATION, stage_pipe[CRUSHING][0], stage_pipe[MALAXATION][1],
                              cmd_fd, report_fd, sensor_fd, config));
    case PRESSING:
        _exit(pressing_main(PRESSING, stage_pipe[MALAXATION][0], -1,
                            cmd_fd, report_fd, sensor_fd, config));
    case QUALITY_CONTROL:
        if (set_signal(SIGTERM, SIG_DFL, 0) == -1)
            _exit(1);
        _exit(quality_control_main(qc_sensor_pipe[0], report_fd, config));
    default:
        _exit(1);
    }
}

static _Noreturn void run_viewer_child(void)
{
    if (setup_child_signals(0) == -1)
        _exit(1);
    ipc_keep_viewer_fds();
    _exit(viewer_main(snapshot_pipe[0], close_pipe[1]));
}

/* A failed fork can leave some children and all pipes open. */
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
    for (int worker = 0; worker < NUM_WORKERS; worker++)
        reset_record(&workers[worker], worker_name[worker]);
    reset_record(&viewer, "VIEWER");

    /* Set up signals and create the pipes before any child starts. */
    if (setup_supervisor_signals() == -1 || ipc_create_pipes() == -1)
        return -1;

    fflush(NULL);  /* Children inherit the parent's stdio buffers. */

    for (int worker = 0; worker < NUM_WORKERS; worker++) {
        pid_t pid = fork();

        if (pid == -1)
            return abort_startup();
        if (pid == 0)
            run_worker_child(worker, config);
        workers[worker].pid = pid;
        workers[worker].state = PROC_RUNNING;
    }

    pid_t pid = fork();
    if (pid == -1)
        return abort_startup();
    if (pid == 0)
        run_viewer_child();
    viewer.pid = pid;
    viewer.state = PROC_RUNNING;

    /* Drop unused pipe ends so downstream readers can reach EOF. */
    ipc_keep_supervisor_fds();
    return 0;
}

//Send signal_number to one running child. Returns 1 if a signal was sent.
static int kill_child(ChildProc *child, int signal_number)
{
    if (child->state != PROC_RUNNING || child->pid <= 0)
        return 0;

    //ESRCH means we couldn't find the target process
    if (kill(child->pid, signal_number) == -1) {
        if (errno != ESRCH)
            perror("kill");
        return 0;
    }
    return 1;
}
//Send a signal specifically to QC
int pm_signal_qc(int signal_number)
{
    return kill_child(&workers[QUALITY_CONTROL], signal_number);
}
//Send a signal to all children still running
int pm_signal_all(int signal_number)
{
    int worker, sent = 0;

    for (worker = 0; worker < NUM_WORKERS; worker++)
        sent += kill_child(&workers[worker], signal_number);
    sent += kill_child(&viewer, signal_number);
    return sent;
}

//Blocking waitpid() for one child, retried if a signal interrupts it.
static int reap_child(ChildProc *child)
{
    pid_t wait_result;

    if (child->state != PROC_RUNNING)
        return 0;                       //never started, or already reaped

    do {
        wait_result = waitpid(child->pid, &child->status, 0);
    } while (wait_result == -1 && errno == EINTR);

    if (wait_result == child->pid) {
        child->state = PROC_REAPED;
        return 0;
    }

    if (errno == ECHILD)
        child->state = PROC_LOST;
    fprintf(stderr, "waitpid %s (pid %d): %s\n",
            child->name, (int) child->pid, strerror(errno));
    return -1;
}

//The record of the running child with this PID, or NULL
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

ChildProc *pm_reap_next(void)
{
    pid_t pid;
    int status;

    do {
        pid = waitpid(-1, &status, WNOHANG);
    } while (pid == -1 && errno == EINTR);

    if (pid == 0) {
        errno = 0;
        return NULL;
    }
    if (pid == -1 && errno == ECHILD) {
        int missing = 0;

        /* The kernel has no children left. Never signal these stale PIDs. */
        for (int i = 0; i <= NUM_WORKERS; i++) {
            ChildProc *child = i < NUM_WORKERS ? &workers[i] : &viewer;
            if (child->state == PROC_RUNNING) {
                child->state = PROC_LOST;
                missing++;
            }
        }
        if (missing)
            fprintf(stderr, "waitpid: exit status missing for %d recorded children\n", missing);
        errno = missing ? ECHILD : 0;
        return NULL;
    }
    if (pid == -1) {
        int error = errno;
        perror("waitpid");
        errno = error;
        return NULL;
    }

    ChildProc *child = find_running_child(pid);
    if (child == NULL) {
        fprintf(stderr, "waitpid: reaped unknown child pid %d\n", (int) pid);
        errno = EPROTO;
        return NULL;
    }

    child->status = status;
    child->state = PROC_REAPED;
    return child;
}

int pm_kill_and_reap_all(void)
{
    int worker;
    int result = 0;

    /* Signal everyone before waiting for any one child. */
    pm_signal_all(SIGKILL);

    for (worker = 0; worker < NUM_WORKERS; worker++)
        if (reap_child(&workers[worker]) == -1)
            result = -1;
    if (reap_child(&viewer) == -1)
        result = -1;

    return result;
}
