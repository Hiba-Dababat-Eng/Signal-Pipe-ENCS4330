/*
 * Main entry point for the olive press simulation.
 * Loads the configuration, starts the supervisor,
 * and returns the final exit status.
 */

#include "config.h"
#include "supervisor.h"

int main(int argc, char *argv[])
{
    Config config;    //variable to store simulation settings (number of batches, processing times, and sensor thresholds).
    const char *config_path = (argc > 1) ? argv[1] : CONFIG_DEFAULT_PATH;  //choose configuration file
    LoopResult result;

    /* Load the configuration before starting any processes */
    if (config_load(config_path, &config) == -1)
        return 2;  //exit without starting the children if loading fails

    /* Start the simulation */
    result = supervisor_run(&config, LOG_DEFAULT_PATH);

    /* Clean up and return the exit status */
    return supervisor_finish(result);  //0 is success and q means production failed
}

