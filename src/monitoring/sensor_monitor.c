#include "supervisor.h"
#include <math.h>


//Process a sensor report received from Quality Control.
 /*
 * Returns:
 * SENSOR_RESULT_NORMAL
 * SENSOR_RESULT_WARNING
 * SENSOR_RESULT_CRITICAL
 * SENSOR_RESULT_EMERGENCY
 * SENSOR_RESULT_ERROR
 */
SensorResult sensor_monitor_process(
    SystemState *state,
    const Message *message,
    int critical_limit
)
{
    if (state == NULL || message == NULL) {
        return SENSOR_RESULT_ERROR;
    }

    if (critical_limit <= 0) {
        return SENSOR_RESULT_ERROR;
    }

    /* Validate message type and source */
    if (message->type != MSG_SENSOR_UPDATE ||
        message->source != QUALITY_CONTROL) {
        return SENSOR_RESULT_ERROR;
    }

    if (message->count <= 0 || message->count > NUM_STAGES) {
        return SENSOR_RESULT_ERROR;
    }

    /* Validate sensor level */
    if (message->level < LEVEL_NORMAL ||
        message->level > LEVEL_CRITICAL) {
        return SENSOR_RESULT_ERROR;
    }

    if (!isfinite(message->temperature) || !isfinite(message->pressure)) {
        return SENSOR_RESULT_ERROR;
    }

    int stage = message->count - 1;

    /* Keep the latest valid reading for the visualization snapshot */
    state->latest_temperature[stage] = message->temperature;
    state->latest_pressure[stage] = message->pressure;
    state->latest_level[stage] = message->level;

    if (message->level != LEVEL_CRITICAL) {
        state->critical_counts[stage] = 0;
        return message->level == LEVEL_NORMAL ? SENSOR_RESULT_NORMAL : SENSOR_RESULT_WARNING;
    }

    if (++state->critical_counts[stage] >= critical_limit)
        return SENSOR_RESULT_EMERGENCY;
    return SENSOR_RESULT_CRITICAL;
}
