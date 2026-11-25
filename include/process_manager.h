#ifndef PROCESS_MANAGER_H
#define PROCESS_MANAGER_H

#include <signal.h>
#include <sys/types.h>
#include "common.h"
#include "config.h"

// Tracks each child from creation until its exit is collected.
typedef enum {
    PROC_NOT_STARTED,
    PROC_RUNNING,
    PROC_REAPED,
    PROC_LOST           // The kernel has no child to wait for and no exit status was collected.
} ProcState;

// Information the Supervisor keeps about each child.
typedef struct {
    const char *name;
    pid_t pid;
    ProcState state;
    int status;          // Exit status from waitpid(), valid in PROC_REAPED.
} ChildProc;

// Signal handlers update these flags; the actual work happens in the main loops.
extern volatile sig_atomic_t shutdown_requested; // Counts Ctrl+C requests (up to 2).
extern volatile sig_atomic_t child_exited;        // SIGCHLD: a child may have exited.
extern volatile sig_atomic_t pause_requested;     // SIGUSR1 pauses, SIGUSR2 resumes.

// One record for each worker, plus a separate record for the viewer.
extern ChildProc workers[NUM_WORKERS];
extern ChildProc viewer;

// Starting functions for the worker processes.
// Each worker receives only the pipe descriptors it needs.
// An unused descriptor is passed as -1.
int reception_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config);
int cleaning_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config);
int washing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config);
int crushing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config);
int malaxation_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config);
int pressing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *config);

// QC reads sensor observations instead of production batches.
int quality_control_main(int sensor_fd, int report_fd, const Config *config);

// The viewer receives snapshots and sends readiness/close notifications.
int viewer_main(int snapshot_fd, int close_fd);
int viewer_headless_main(int snapshot_fd, int close_fd);

// Creates the pipes and starts all workers and the viewer.
// If startup fails, it cleans up the children already created.
int pm_start_children(const Config *config);

// Checks for a terminated child using waitpid() without blocking.
// Returns its record, or NULL with errno 0 if there is nothing to reap.
// A nonzero errno on NULL means a waitpid() or lifecycle error.
ChildProc *pm_reap_next(void);

// Sends a signal to running children without waiting for them to exit.
int pm_signal_all(int sig);
int pm_signal_qc(int sig);

// Forcefully stops and reaps any children still running.
int pm_kill_and_reap_all(void);

#endif

