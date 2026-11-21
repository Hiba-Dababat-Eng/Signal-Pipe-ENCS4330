
#include "supervisor.h"
#include <stdlib.h>
#include <string.h>

/* Initialize the complete system state */
int system_state_init(SystemState *state)
{
    if (state == NULL) {
        return -1;
    }

    memset(state, 0, sizeof(SystemState));

    state->mode = SYSTEM_INIT;

    for (int i = 0; i < NUM_WORKERS; i++) {
        state->worker_states[i] = MS_IDLE;
    }

    /* No sensor reading received yet */
    for (int i = 0; i < NUM_STAGES; i++) {
        state->latest_temperature[i] = SENSOR_NO_READING;
        state->latest_pressure[i] = SENSOR_NO_READING;
        state->latest_level[i] = LEVEL_NORMAL;
    }

    state->batch_tracking.admitted = NULL;
    state->batch_tracking.capacity = 0;

    state->timers = NULL;
    state->timer_count = 0;
    state->timer_capacity = 0;

    return 0;
}

/* Release dynamically allocated memory */
void system_state_destroy(SystemState *state)
{
    if (state == NULL) {
        return;
    }

    free(state->batch_tracking.admitted);
    state->batch_tracking.admitted = NULL;
    state->batch_tracking.capacity = 0;

    free(state->timers);
    state->timers = NULL;
    state->timer_count = 0;
    state->timer_capacity = 0;
}

/* Update the state of a specific worker */
int system_state_update_worker(
    SystemState *state,
    ProcessType worker,
    MachineState new_status
)
{
    if (state == NULL) {
        return -1;
    }

    if (worker < RECEPTION || worker > QUALITY_CONTROL) {
        return -1;
    }

    if (new_status < MS_IDLE || new_status > MS_STOPPED) {
        return -1;
    }

    state->worker_states[worker] = new_status;

    return 0;
}

/* Update the overall system mode */
int system_state_set_mode(
    SystemState *state,
    SystemMode new_mode
)
{
    if (state == NULL) {
        return -1;
    }

    if (new_mode < SYSTEM_INIT || new_mode > SYSTEM_FINISHED) {
        return -1;
    }

    state->mode = new_mode;

    return 0;
}
