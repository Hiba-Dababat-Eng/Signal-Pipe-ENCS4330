#ifndef PROTOCOL_H
#define PROTOCOL_H

/*
 * SHARED HEADER - everything that travels through the pipes.
 * (Formerly batch.h, messages.h and snapshot.h; definitions unchanged.)
 *   Batch        stage -> next stage
 *   MessageType  report types
 *   CommandType  Supervisor -> worker commands
 *   Message      worker -> Supervisor reports
 *   Snapshot     Supervisor -> OpenGL viewer
 */

#include <limits.h>
#include <stdint.h>
#include "common.h"

/* ------------------------------------------------------------------ */
/* Batch                                                               */
/* ------------------------------------------------------------------ */

/* SHARED - unchanged from the architecture / Member 2's copy */
typedef struct {
    int batch_id;
    float original_quantity;
    float current_quantity;
    ProcessType current_stage;
    MachineState status;
} Batch;

/* ------------------------------------------------------------------ */
/* MessageType                                                         */
/* ------------------------------------------------------------------ */

/* SHARED - from the architecture / Member 2's copy.
 * Only change: MSG_WORKER_READY appended (agreed decision N1), so all
 * earlier values keep their numbers. */
typedef enum {
    MSG_BATCH_RECEIVED,
    MSG_STAGE_STARTED,
    MSG_STAGE_COMPLETED,
    MSG_SENSOR_UPDATE,
    MSG_WARNING,
    MSG_ERROR,
    MSG_CONVEYOR_STOPPED,
    MSG_CONVEYOR_STARTED,
    MSG_END_OF_INPUT,
    MSG_WORKER_FINISHED,
    MSG_WORKER_READY        /* N1: sent once after the worker's setup; required field: source.
                               Part of the Supervisor startup barrier. */
} MessageType;

/* ------------------------------------------------------------------ */
/* CommandType                                                         */
/* ------------------------------------------------------------------ */

typedef enum {
    CMD_STOP,
    CMD_SHUTDOWN
} CommandType;

/* Only the QC command pipe uses this record, including for emergency STOP. */
typedef struct {
    uint64_t shutdown_token;
    CommandType type;
} QcCommand;

/* ------------------------------------------------------------------ */
/* Message                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    MessageType type;
    ProcessType source;
    ProcessType section;
    int batch_id;
    MachineState state;
    SensorLevel level;
    float temperature;
    float pressure;
    float quantity;
    int count;
    int error_code;
    uint64_t shutdown_token; /* QC FINISHED echoes the processed shutdown command. */
} Message;

_Static_assert(sizeof(Message) <= PIPE_BUF,
               "Message must fit in PIPE_BUF for atomic pipe writes");

/* ------------------------------------------------------------------ */
/* Snapshot                                                            */
/* ------------------------------------------------------------------ */

/*
 * SHARED - agreed visualization snapshot (initial version).
 *
 * One fixed-size picture of the machine, sent Supervisor -> viewer.
 * Values come from their authoritative modules:
 *   SystemState (Member 2): mode, worker_state <- worker_states,
 *     injected, completed, temperature/pressure/level <- latest_*
 *   workers[] (Member 1):   worker_alive (1 while state == PROC_RUNNING)
 * temperature/pressure == SENSOR_NO_READING means "no reading yet"; the
 * level of such a section is LEVEL_NORMAL only as a default, not a real
 * normal reading, so draw it as "no data".
 * The viewer only draws it; it makes no decisions.
 */
typedef struct {
    SystemMode   mode;
    MachineState worker_state[NUM_WORKERS];
    int          worker_alive[NUM_WORKERS];   /* 1 = process still running */
    int          injected;
    int          completed;
    float        temperature[NUM_STAGES];
    float        pressure[NUM_STAGES];
    SensorLevel  level[NUM_STAGES];
} Snapshot;

_Static_assert(sizeof(Snapshot) <= PIPE_BUF,
               "Snapshot must fit in PIPE_BUF for atomic pipe writes");

#endif
