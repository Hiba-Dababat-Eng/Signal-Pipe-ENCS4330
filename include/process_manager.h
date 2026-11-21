#ifndef PROCESS_MANAGER_H
#define PROCESS_MANAGER_H


#include <signal.h>
#include <sys/types.h>
#include "common.h"
#include "config.h"

/* Process-level state of one child */
typedef enum {
    PROC_NOT_STARTED,   // fork() not done (or failed), the supervisor hasn't successfully created this child
    PROC_RUNNING,       // fork() succeeded, child not reaped yet
    PROC_REAPED         // waitpid() collected the child
} ProcState; //represents the lifecycle state of a child process from the supervisor's perspective

/* One record per child process */
typedef struct {
    const char *name;    // stores the name of the child process as a string
    pid_t pid;           // child's PID returned by fork(), 0 if not started
    ProcState state;     //lifecycle state
    int status;          //termination status that waitpid() collects (used to determine whether the child exited normally or was terminated by a signal)
    int exit_expected;   /* 1 if the Supervisor requested this termination
                            (rollback, later CMD_STOP/CMD_SHUTDOWN/SIGTERM/SIGKILL).
                            It does NOT mean production succeeded. A natural
                            EOF exit keeps 0; */
} ChildProc;

/* Signal flags - set only by signal handlers */
extern volatile sig_atomic_t shutdown_requested;  // The supervisor has received a shutdown request. Supervisor: SIGINT (Ctrl+C)
                                                  // Counts Ctrl+C presses: 0, 1 (drain), 2 (force stop); stays at 2
extern volatile sig_atomic_t child_exited;        // Tells the supervisor to check for terminated children. Supervisor: SIGCHLD

/* Workers only: SIGUSR1 sets it (pause), SIGUSR2 clears it (resume).
 * The handlers are installed before xxx_main() runs; stage code only
 * reads this flag at safe points and must not install its own handlers.
 * Startup release: Reception starts with pause_requested = 1 and must not
 * inject any batch until the Supervisor clears it with SIGUSR2 (sent once
 * every worker has reported MSG_WORKER_READY and the viewer is ready). */
extern volatile sig_atomic_t pause_requested; //a worker should pause or resume

/* Index = ProcessType (RECEPTION ... QUALITY_CONTROL) */
extern ChildProc workers[NUM_WORKERS]; //declares an array of 7 ChildProc records

/* The OpenGL child is tracked separately: it is not a production worker */
extern ChildProc viewer;

/*
 * Child entry functions, each function is the starting point for one worker process
 *   Stages team : reception_main ... pressing_main
 *   QC developer: quality_control_main
 *   OpenGL dev  : viewer_main
 *
 * An fd argument is -1 when that worker does not use it
 * (Reception has no in_fd, Pressing has no out_fd, QC has neither).
 * config points to the validated settings inherited across fork().
 * The returned value becomes the child's exit code.
 */
// id -> identifies the worker
// in_fd ->receives olive batches from the previous stage
// out_fd -> sends processed batches to the next stage
// cmd_fd -> receives commands from the supervisor
// report_fd -> sends status reports to the supervisor
// fd stands for file descriptor which is a small integer that a process uses to access an open resource, such as a pipe.

int reception_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, const Config *config); //runs the reception stage
int cleaning_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, const Config *config); //runs the cleaning stage
int washing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, const Config *config);
int crushing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, const Config *config);
int malaxation_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, const Config *config);
int pressing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, const Config *config); //runs the pressing stage
int quality_control_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, const Config *config); //runs the quality control logic

int viewer_main(int snapshot_fd, int close_fd);
// snapshot_fd -> receives simulation updates from the supervisor, e.x: reception is running, washing is paused.
// close_fd -> sends 'R' (OpenGL ready) and 'C' (window-close request) to the supervisor

/* Install the Supervisor's signal handlers, create the 15 pipes,
 * then fork the 7 workers and the viewer.
 * Returns 0 on success. On failure, already-created children are killed
 * and reaped, all pipe descriptors are closed, and -1 is returned.
 * Call it ONCE per program run: it resets the child table, so a second
 * call would lose track of running children. After a failure the program
 * exits (no retries, N2). */
int pm_start_children(const Config *config); //starts the child processes required by the olive press simulation

/* Reap one terminated child without blocking (waitpid WNOHANG).
 * Returns its updated record (workers[i] or &viewer), or NULL.
 * When it returns NULL, check errno:
 *     errno == 0  nothing (more) to reap - the normal case
 *     errno != 0  waitpid() failed, or the table shows a child running that
 *                 is not our child (ECHILD); already reported on stderr
 * Call it in a loop after child_exited is set:
 *     child_exited = 0;
 *     while ((c = pm_reap_next()) != NULL) { ... }
 *     if (errno != 0) { ... lifecycle error ... }
 * It only records facts; deciding whether the exit is an error is not done here. */
ChildProc *pm_reap_next(void); //returns a pointer to a ChildProc structure because when a child terminates, the supervisor needs to know which child it was

/* Send sig (e.g. SIGTERM) to every child still recorded as running, and
 * mark it exit_expected. Reaped children and invalid PIDs are never
 * signalled; a child that already vanished (ESRCH) is skipped.
 * Returns how many children were signalled. Does not reap. */
int pm_signal_all(int sig);

/* Startup rollback / final escalation: SIGKILL every running child, then
 * reap it. A child stuck in the kernel can delay the blocking wait.
 * Returns 0 if every child was reaped, -1 if any waitpid() failed. */
int pm_kill_and_reap_all(void); //sends SIGKILL to every child recorded as running, then uses waitpid() to collect the terminated children so they don't remain zombies

#endif
