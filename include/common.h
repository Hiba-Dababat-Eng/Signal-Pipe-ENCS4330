#ifndef COMMON_H
#define COMMON_H


#define NUM_STAGES 6 //The physical production stages (reception, cleaning, washing, crushing, malaxation, pressing)
#define NUM_WORKERS 7 //The six production stages plus quality control
#define NUM_PROCESSES 9 //The seven workers, the OpenGL viewer and the supervisor

/* Temperature/pressure value meaning "no sensor reading received yet".
 * Quality Control must never report a negative temperature or pressure,
 * so this value can never be a real reading in our simulation. */
#define SENSOR_NO_READING (-1.0f)

typedef enum {
    RECEPTION,
    CLEANING,
    WASHING,
    CRUSHING,
    MALAXATION,
    PRESSING,
    QUALITY_CONTROL,
    SUPERVISOR
} ProcessType;

typedef enum {
    MS_IDLE, //machine is ready but not currently processing
    MS_RUNNING, //machine is operating
    MS_PAUSED, //machine is temporarily paused
    MS_ERROR, //machine encountered an error
    MS_FINISHED, //machine finished its assigned job
    MS_STOPPED //machine has been stopped
} MachineState; //represents the current operational condition of a machine stage

typedef enum {
    SYSTEM_INIT, //system is initializing and preparing to start
    SYSTEM_RUNNING, //system is operating normally
    SYSTEM_PAUSED, //system operation is temporarily paused
    SYSTEM_DRAINING, //no new olives are introduced, existing batches are allowed to finish
    SYSTEM_EMERGENCY, //a serious problem requires emergency handling
    SYSTEM_SHUTTING_DOWN, //system is performing shutdown operations (perfornming clean up like closing pipes and reaping children)
    SYSTEM_FINISHED //system has completed its operation
} SystemMode; //represents the overall operating state of the entire olive press system, not just the state of one machine

typedef enum {
    LEVEL_NORMAL,
    LEVEL_WARNING,
    LEVEL_CRITICAL
} SensorLevel; //how serious a sensor reading is

#endif
