/*
 * main.c - where olive_press starts.
 *
 * Usage: ./olive_press [config file]      (default: config/machine.txt)
 *
 *   1. load and check the configuration (config.c)
 *   2. run the Supervisor until production ends or must stop (supervisor.c)
 *   3. shut everything down and return the exit code (supervisor.c)
 *
 * Exit code: 0 = production completed cleanly, 1 = it did not,
 *            2 = invalid configuration (nothing was started).
 */

#include "config.h"
#include "supervisor.h"

int main(int argc, char *argv[])
{
    Config config;
    const char *config_path = (argc > 1) ? argv[1] : CONFIG_DEFAULT_PATH;
    LoopResult result;

    /* Loaded once, before any fork(): every child inherits the same copy */
    if (config_load(config_path, &config) == -1)
        return 2;

    result = supervisor_run(&config, LOG_DEFAULT_PATH);
    return supervisor_finish(result);
}
