#ifndef CONFIG_H
#define CONFIG_H

#include "common.h"

/*
 * User-defined values, loaded once from a key=value text file by the
 * Supervisor before any fork(); every child inherits the loaded copy.
 * Per-stage values are six numbers in pipeline order:
 *   RECEPTION CLEANING WASHING CRUSHING MALAXATION PRESSING
 */

#define CONFIG_DEFAULT_PATH "config/machine.txt"

typedef struct {
    int   total_batches;                 /* batches Reception injects          */
    float batch_size;                    /* initial olive quantity per batch    */
    float stage_time_min[NUM_STAGES];    /* processing time range, seconds      */
    float stage_time_max[NUM_STAGES];
    int   stage_timeout[NUM_STAGES];     /* max active processing time, seconds */
    float temp_warn;                     /* sensor thresholds (QC units)        */
    float temp_crit;
    float pressure_warn;
    float pressure_crit;
    int   critical_limit;                /* critical readings -> emergency      */
    int   use_openmp;                    /* 0 = off, 1 = on                     */
} Config;

/* Read and validate the file. Returns 0, or -1 after printing the reason
 * on stderr (the program must then stop: there are no silent defaults). */
int config_load(const char *path, Config *cfg);

#endif
