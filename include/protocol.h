#ifndef PROTOCOL_H
#define PROTOCOL_H

//Data exchanged between workers, the supervisor, and the viewer
#include <limits.h>
#include "common.h"



typedef struct {
    int batch_id;
    float original_quantity; // removed_debris + removed_soil + current_quantity == original_quantity
    float current_quantity; // after Pressing: oil + vegetable_water + pomace == current_quantity
    ProcessType current_stage;
    float removed_debris;
    float removed_soil;
    float oil;
    float vegetable_water;
    float pomace;
} Batch; //the olives moving through production



typedef struct {
    ProcessType stage;
    int batch_id;
    float temperature;
    float pressure;
} SensorMessage;

_Static_assert(sizeof(SensorMessage) <= PIPE_BUF,
               "SensorMessage must fit in one atomic pipe write");

typedef enum {
    MSG_BATCH_RECEIVED,     //reception admitted batch_id (quantity)
    MSG_STAGE_STARTED,      //a stage began processing batch_id
    MSG_STAGE_COMPLETED,    //a stage completed processing
    MSG_SENSOR_UPDATE,      //classified temperature/pressure reading from QC
    MSG_ERROR,              //FATAL worker failure: the worker is about to exit
    MSG_CONVEYOR_STOPPED,   //reception's container is empty
    MSG_CONVEYOR_STARTED,   //a full container is in place
    MSG_END_OF_INPUT,       //no new batches will be admitted
    MSG_WORKER_FINISHED,    //worker finished successfully
    MSG_WORKER_READY        //worker initialized and is ready
} MessageType;



typedef enum {
    CMD_STOP,               //emergency: stop at once, forward nothing more
    CMD_SHUTDOWN            //finish accepted work, then finish
} CommandType; //commands from supervisor to workers



// QC sensor updates use count = stage + 1.
// End-of-input and worker finish reports use count for batch totals.
typedef struct {
    MessageType type;
    ProcessType source;
    int batch_id;

    SensorLevel level;
    float temperature;
    float pressure;

    float quantity;
    int count;

    float oil;
    float vegetable_water;
    float pomace;
} Message;

_Static_assert(sizeof(Message) <= PIPE_BUF, "Message must fit in PIPE_BUF for atomic pipe writes");
//PIPE_BUF is the maximum size that POSIX guarantees can be written atomically to a pipe.


typedef struct {
    SystemMode   mode;
    MachineState worker_state[NUM_WORKERS];
    int          worker_alive[NUM_WORKERS];
    int          injected;
    int          completed;
    float        temperature[NUM_STAGES];
    float        pressure[NUM_STAGES];
    SensorLevel  level[NUM_STAGES];
    float        oil_produced;
    float        vegetable_water_produced;
    float        pomace_produced;
} Snapshot; //Snapshot of the machine state sent to the viewer about 10 times per second.

_Static_assert(sizeof(Snapshot) <= PIPE_BUF,
               "Snapshot must fit in PIPE_BUF for atomic pipe writes");

#endif
