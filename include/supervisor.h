
#ifndef SUPERVISOR_H
#define SUPERVISOR_H

/*
 * SHARED HEADER - the Supervisor process.
 * (Formerly supervisor.h, control_logic.h, monitoring.h, supervisor_loop.h
 * and logger.h; declarations unchanged.)
 *
 *   Member 2 - monitoring and control logic:
 *     SupervisorEvent, SupervisorAction, SystemState, production tracking,
 *     sensor monitoring, timeouts, state management, decision functions
 *   Member 1 - event loop and event log (last section)
 */

#include "protocol.h"
#include "config.h"
#include <time.h>
#include <stddef.h>

/* ================================================================== */
/* Member 2: monitoring and control logic                             */
/* ================================================================== */

/* ------------------------------------------------------------------ */
/* SupervisorEvent                                                     */
/* ------------------------------------------------------------------ */

/* Supervisor Event */
typedef struct {
    Message message;
    struct timespec received_at;
} SupervisorEvent;

/* ------------------------------------------------------------------ */
/* SupervisorAction                                                    */
/* ------------------------------------------------------------------ */

/* Supervisor Action Types */
typedef enum {
    ACTION_NONE,
    ACTION_LOG_WARNING,
    ACTION_PAUSE_STAGE,
    ACTION_RESUME_STAGE,
    ACTION_STOP_INPUT,
    ACTION_EMERGENCY_STOP,
    ACTION_SHUTDOWN
} SupervisorActionType;

/* Supervisor Action */
typedef struct {
    SupervisorActionType type;
    ProcessType target;
} SupervisorAction;

/* ------------------------------------------------------------------ */
/* SystemState                                                         */
/* ------------------------------------------------------------------ */

/* Batch Tracking */
typedef struct {
    struct {
        int id;
        int completed;
    } *admitted;
    int capacity;
} BatchTracking;

/* Stage Processing Timer */
typedef struct {
    int batch_id;
    ProcessType stage;
    struct timespec started_at;
    int active;
    double paused_seconds;   /* intentional pause time while this timer ran */
} StageTimer;

/* Complete Supervisor System State */
typedef struct {
    SystemMode mode;

    MachineState worker_states[NUM_WORKERS];

    int injected;
    int completed;

    int end_of_input;
    int shutting_down;

    int critical_counts[NUM_STAGES];

    /* Latest valid sensor reading per production section (for snapshots).
     * Temperature/pressure are SENSOR_NO_READING until the first reading.
     * latest_level starts as LEVEL_NORMAL only as a default: it does NOT
     * mean the sensor reported a normal condition. Check the temperature
     * for SENSOR_NO_READING first. */
    float latest_temperature[NUM_STAGES];
    float latest_pressure[NUM_STAGES];
    SensorLevel latest_level[NUM_STAGES];

    /* Per-stage processing limit in seconds, copied from the configuration.
     * 0 means "use the batch_timeout argument" (the old single limit). */
    int stage_timeout[NUM_STAGES];

    /* Intentional pauses decided by the Supervisor (CLOCK_MONOTONIC).
     * The pause starts when PAUSE_STAGE is decided, not when the worker
     * actually receives SIGUSR1 - a small, accepted approximation. */
    int stage_paused[NUM_STAGES];
    struct timespec paused_since[NUM_STAGES];

    BatchTracking batch_tracking;

    StageTimer *timers;
    int timer_count;
    int timer_capacity;

} SystemState;

/* ------------------------------------------------------------------ */
/* Production tracking                                                 */
/* ------------------------------------------------------------------ */

int production_record_injected(
    SystemState *state,
    const Message *message
);

int production_batch_admitted(const SystemState *state, int batch_id);

int production_record_completed(
    SystemState *state,
    const Message *message
);

int production_end_input(
    SystemState *state,
    const Message *message
);

/* ------------------------------------------------------------------ */
/* Sensor monitoring                                                   */
/* ------------------------------------------------------------------ */

/* Sensor monitoring results */
typedef enum {
    SENSOR_RESULT_ERROR = -1,
    SENSOR_RESULT_NORMAL = 0,
    SENSOR_RESULT_WARNING = 1,
    SENSOR_RESULT_CRITICAL = 2,
    SENSOR_RESULT_EMERGENCY = 3
} SensorResult;

/* Process sensor updates */
SensorResult sensor_monitor_process(
    SystemState *state,
    const Message *message,
    int critical_limit
);

/* ------------------------------------------------------------------ */
/* Timeouts                                                            */
/* ------------------------------------------------------------------ */

/* Start monitoring a batch at a production stage */
int timeout_monitor_start(
    SystemState *state,
    const Message *message
);

/* Stop monitoring after stage completion */
int timeout_monitor_complete(
    SystemState *state,
    const Message *message
);

/* Intentional pause / resume of a stage: paused time does not count */
int timeout_monitor_pause(
    SystemState *state,
    ProcessType stage
);

int timeout_monitor_resume(
    SystemState *state,
    ProcessType stage
);

/* Check whether any active stage timer has expired */
int timeout_monitor_check(
    SystemState *state,
    int batch_timeout,
    int *overdue_batch_id,
    ProcessType *overdue_stage
);

/* ------------------------------------------------------------------ */
/* State management                                                    */
/* ------------------------------------------------------------------ */

int system_state_init(SystemState *state);
void system_state_destroy(SystemState *state);

int system_state_update_worker(
    SystemState *state,
    ProcessType worker,
    MachineState new_status
);

int system_state_set_mode(
    SystemState *state,
    SystemMode new_mode
);

/* ------------------------------------------------------------------ */
/* Decision functions                                                  */
/* ------------------------------------------------------------------ */

/* Supervisor Decision Logic */
SupervisorAction supervisor_decide(
    const SupervisorEvent *event,
    SystemState *state,
    int critical_limit,
    int batch_timeout
);

/* Check periodically after handling reports already queued for this pass. */
SupervisorAction supervisor_check_timeouts(
    SystemState *state,
    int batch_timeout
);

/*
 * Decide about a worker process that has exited.
 * Member 1 reaps the child with waitpid() and passes the raw status.
 * Call it only AFTER the reports waiting in the shared pipe have been
 * given to supervisor_decide() (the final MSG_WORKER_FINISHED may still
 * be in the pipe when the exit is seen).
 * Normal only if the worker reported MSG_WORKER_FINISHED (accepted by
 * supervisor_decide) and exited with code 0; otherwise an emergency,
 * unless the Supervisor is already shutting down.
 */
SupervisorAction supervisor_worker_exited(
    SystemState *state,
    ProcessType worker,
    int status
);

/* ================================================================== */
/* Member 1: event loop and event log                                 */
/* ================================================================== */

/* ------------------------------------------------------------------ */
/* Event loop (Component 5)                                            */
/* ------------------------------------------------------------------ */

/*
 * Independent of GLUT: poll() on the report and viewer pipes with a
 * bounded timeout. Member 2 decides (supervisor_decide), this loop executes.
 */

/* Why the loop ended; supervisor_finish() performs the matching shutdown.
 * A 1st Ctrl+C / window close makes the loop drain the accepted batches
 * (CMD_SHUTDOWN to Reception only); if that completes, the result is
 * LOOP_PRODUCTION_DONE. LOOP_USER_SHUTDOWN means the user's shutdown could
 * NOT drain: a 2nd request, the drain deadline, or before startup ended. */
typedef enum {
    LOOP_PRODUCTION_DONE,   /* Member 2: every batch completed (ACTION_SHUTDOWN) */
    LOOP_USER_SHUTDOWN,     /* user shutdown that could not drain: forced stop   */
    LOOP_EMERGENCY,         /* Member 2: ACTION_EMERGENCY_STOP                   */
    LOOP_STARTUP_FAILED,    /* a child or the viewer never became ready          */
    LOOP_IPC_ERROR          /* report pipe or lifecycle error                    */
} LoopResult;

/* Start the 8 children and run until one of the reasons above.
 * Some children may still be running. Call supervisor_finish() with the
 * returned reason. Call once per program run. */
LoopResult supervisor_run(const Config *cfg, const char *log_path);

/* Coordinated shutdown for `result` (Component 6), then close every pipe,
 * free Member 2's state and close the log. Before the final reap:
 *   PRODUCTION_DONE   CMD_SHUTDOWN to QC, final snapshot, snapshot pipe
 *                     closed (viewer EOF); workers exit by themselves
 *                     within 5 s, else SIGTERM, then SIGKILL after 2 s
 *   EMERGENCY / IPC_ERROR / USER_SHUTDOWN
 *                     CMD_STOP to every running worker, snapshot pipe
 *                     closed; 2 s, then SIGTERM, then SIGKILL after 2 s
 *   STARTUP_FAILED    startup rollback (SIGKILL + reap)
 * Returns 0 for validated production and clean worker termination, otherwise 1.
 * An unexpected viewer crash after readiness is tolerated. The final reap
 * after SIGKILL depends on the kernel allowing the child to exit. */
int supervisor_finish(LoopResult result);

/* ------------------------------------------------------------------ */
/* Event log                                                           */
/* ------------------------------------------------------------------ */

/*
 * One line per event in logs/events.log:
 *   [time] [source] [event] [details]
 * Used only by the Supervisor, and opened AFTER the children are
 * forked, so no child inherits the log file.
 * This is the required application log, not debugging output.
 */

#define LOG_DEFAULT_PATH "logs/events.log"

/* Returns 0, or -1 (reason printed with perror) */
int log_open(const char *path);

/* Writes one line and flushes it; does nothing if the log is not open */
void log_event(const char *source, const char *event, const char *details);

/* Returns -1 if any event write, flush, or close failed. */
int log_close(void);

#endif
