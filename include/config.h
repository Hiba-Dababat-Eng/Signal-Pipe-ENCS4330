#ifndef CONFIG_H
#define CONFIG_H

#include "common.h"


//User-defined values, loaded once from a key=value text file by the Supervisor before any fork(); every child inherits the loaded copy.


#define CONFIG_DEFAULT_PATH "config/machine.txt"

#define MAX_TOTAL_BATCHES  1000000  //limit the batch count and size to avoid problems during processing.
#define MAX_BATCH_SIZE     40000.0f //Crushing assumes 250 olives per kg, with a maximum of 10 million olives.

typedef struct {
    int   total_batches;                 //number of batches Reception creates
    float batch_size;                    //initial olive quantity per batch in kg
    float container_capacity;            //kg of olives in one container
    float stage_time_min[NUM_STAGES];    //processing time range, seconds
    float stage_time_max[NUM_STAGES];
    int   stage_timeout[NUM_STAGES];     //max active processing time, seconds
    float temp_warn;                     //sensor thresholds (QC units)
    float temp_crit;                     //temperature warning and critical thresholds
    float pressure_warn;
    float pressure_crit;                  //pressure warning and critical thresholds
    int   critical_limit;                //Consecutive critical readings from one stage required for an emergency
    int   use_openmp;                    //Enables or disables OpenMP processing
} Config;


int config_load(const char *path, Config *cfg); //Load and validate the configuration file.
//Returns 0 on success or -1 if something is invalid.

//Classifies a sensor reading as NORMAL, WARNING, or CRITICAL using the configured thresholds.

//QC uses this function to classify each sensor reading.
SensorLevel config_sensor_level(const Config *cfg, float temperature, float pressure);

#endif
