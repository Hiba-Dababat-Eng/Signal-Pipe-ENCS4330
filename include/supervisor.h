
#ifndef SUPERVISOR_H
#define SUPERVISOR_H



#include "protocol.h"
#include "config.h"
#include <time.h>
#include <stddef.h>

/* ================================================================== */
/* Monitoring and control logic                                       */
/* ================================================================== */

typedef struct {
    Message message;
} SupervisorEvent; //Represents a report passed to the decision logic.


typedef enum {
    ACTION_NONE,
    ACTION_LOG_WARNING,
    ACTION_PAUSE_STAGE,
    ACTION_RESUME_STAGE,
    ACTION_EMERGENCY_STOP,
    ACTION_SHUTDOWN
} SupervisorActionType;  //Supervisor Action Types


typedef struct {
    SupervisorActionType type;
    ProcessType target;
} SupervisorAction;


typedef struct {
    struct {
        int id;
        int completed;
    } *admitted;
    int capacity;
} BatchTracking;

/* One processing timer per stage (STAGE_STARTED .. STAGE_COMPLETED). */
typedef struct {
    int active;
    int batch_id;
    struct timespec started_at;
    double paused_seconds;   /* intentional pause time while this timer ran */
} StageTimer;


typedef struct {
    SystemMode mode;

    MachineState worker_states[NUM_WORKERS];

    int injected;  //number of admitted batches
    int completed;
    float oil_produced;      /* kg, from Pressing's STAGE_COMPLETED reports */
    float vegetable_water_produced;  /* kg, same reports */
    float pomace_produced;   /* kg, same reports */

    int end_of_input;
    int shutting_down;

    int critical_counts[NUM_STAGES];

    float latest_temperature[NUM_STAGES]; // Latest sensor readings for each stage, used by the viewer.
                                         // SENSOR_NO_READING means no reading has been received yet.
    float latest_pressure[NUM_STAGES];
    SensorLevel latest_level[NUM_STAGES];

    int stage_timeout[NUM_STAGES];  // Configured processing timeout for each stage.

    int stage_paused[NUM_STAGES];   // Track whether a stage is paused and when the pause started.
    struct timespec paused_since[NUM_STAGES];

    BatchTracking batch_tracking;   // Track admitted batches and their completion.

    StageTimer timers[NUM_STAGES];   // One processing timer per production stage.

    struct timespec last_progress;  // Time of the last production progress or resume.

} SystemState;


//Records a new batch admitted by Reception.
int production_record_injected(
    SystemState *state,
    const Message *message
);


//Checks whether a batch has entered production.
int production_batch_admitted(const SystemState *state, int batch_id);

//Checks whether a batch is unknown, pending, or completed.
int production_batch_status(const SystemState *state, int batch_id);

//Records a batch completed by Pressing and updates oil production totals.
int production_record_completed(
    SystemState *state,
    const Message *message
);

//Records that Reception will not admit any more batches.
int production_end_input(
    SystemState *state,
    const Message *message
);

/* ------------------------------------------------------------------ */
/* Sensor monitoring                                                   */
/* ------------------------------------------------------------------ */


typedef enum {
    SENSOR_RESULT_ERROR = -1,
    SENSOR_RESULT_NORMAL = 0,
    SENSOR_RESULT_WARNING = 1,
    SENSOR_RESULT_CRITICAL = 2,
    SENSOR_RESULT_EMERGENCY = 3
} SensorResult;   //Sensor monitoring results

//This function receives a sensor report from QC, updates the latest readings, and counts consecutive critical readings.
SensorResult sensor_monitor_process(
    SystemState *state,
    const Message *message,
    int critical_limit
);

/* ------------------------------------------------------------------ */
/* Timeouts                                                            */
/* ------------------------------------------------------------------ */

//Start monitoring a batch at a production stage
int timeout_monitor_start(
    SystemState *state,
    const Message *message
);

//Stop monitoring after stage completion
int timeout_monitor_complete(
    SystemState *state,
    const Message *message
);

//Intentional pause / resume of a stage: paused time does not count
int timeout_monitor_pause(
    SystemState *state,
    ProcessType stage
);

//Resumes timing, excluding paused time.
int timeout_monitor_resume(
    SystemState *state,
    ProcessType stage
);

//Checks whether the stage currently has an active timer.
int timeout_monitor_active(const SystemState *state, ProcessType stage);

//Records when production last made progress.
void timeout_monitor_progress(SystemState *state);

//Checks whether a stage or the whole pipeline has exceeded its timeout.
int timeout_monitor_check(
    SystemState *state,
    int batch_timeout,
    int *overdue_batch_id,
    ProcessType *overdue_stage
);

/* ------------------------------------------------------------------ */
/* State management                                                    */
/* ------------------------------------------------------------------ */


int system_state_init(SystemState *state);  //Initializes the factory's state before starting.
void system_state_destroy(SystemState *state);  //Frees dynamically allocated state data.

int system_state_update_worker(
    SystemState *state,
    ProcessType worker,
    MachineState new_status
);  //Changes one worker's status, such as Washing → RUNNING.

int system_state_set_mode(
    SystemState *state,
    SystemMode new_mode
); //Changes the overall factory mode, such as RUNNING → DRAINING.


/* ------------------------------------------------------------------ */
/* Decision functions                                                  */
/* ------------------------------------------------------------------ */

//Supervisor Decision Logic: It receives a report and the current system state, then returns an action.
SupervisorAction supervisor_decide(
    const SupervisorEvent *event,
    SystemState *state,
    int critical_limit,
    int batch_timeout
);

//Called periodically by the Supervisor to detect processing timeouts, even when no new reports arrive.
SupervisorAction supervisor_check_timeouts(
    SystemState *state,
    int batch_timeout
);

//Evaluates a worker's actual process exit using the status collected by waitpid()
SupervisorAction supervisor_worker_exited(
    SystemState *state,
    ProcessType worker,
    int status
);

/* ------------------------------------------------------------------ */
/* Event loop                                                         */
/* ------------------------------------------------------------------ */


typedef enum {
    LOOP_PRODUCTION_DONE,   //All admitted batches completed.
    LOOP_USER_SHUTDOWN,     //User requested shutdown, but normal draining couldn't finish.
    LOOP_EMERGENCY,         //A serious problem required an emergency stop.
    LOOP_STARTUP_FAILED,    //A worker or viewer failed to start correctly.
    LOOP_IPC_ERROR          //A communication or process-management error occurred.
} LoopResult;

//It starts the eight child processes and runs the event loop, where it receives reports, checks timers, and executes actions.
LoopResult supervisor_run(const Config *cfg, const char *log_path);


// Shut down all processes and clean up resources based on the loop result.
// Normal completion: finish remaining reports, verify workers, and close pipes.
// Emergency or forced shutdown: stop workers, escalating to signals if needed.
// Startup failure: terminate and reap any children already created.
// Returns 0 for successful completion, 1 otherwise.
int supervisor_finish(LoopResult result);

// Event logging
// Events are written to logs/events.log by the Supervisor only.
// Format: [time] [source] [event] [details]

#define LOG_DEFAULT_PATH "logs/events.log"

// Open the log file. Returns 0 on success, -1 on failure.
int log_open(const char *path);

// Write an event to the log and flush it.
void log_event(const char *source, const char *event, const char *details);

// Close the log. Returns -1 if writing or closing failed.
int log_close(void);

#endif

