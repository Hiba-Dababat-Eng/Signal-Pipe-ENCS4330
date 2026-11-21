
#include "supervisor.h"

/*
 * Process a sensor report received from Quality Control.
 *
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

    /* Validate monitored production section */
    if (message->section < RECEPTION ||
        message->section > PRESSING) {
        return SENSOR_RESULT_ERROR;
    }

    /* Validate sensor level */
    if (message->level < LEVEL_NORMAL ||
        message->level > LEVEL_CRITICAL) {
        return SENSOR_RESULT_ERROR;
    }

    int section_index = (int)message->section;

    /* Keep the latest valid reading for the visualization snapshot */
    state->latest_temperature[section_index] = message->temperature;
    state->latest_pressure[section_index] = message->pressure;
    state->latest_level[section_index] = message->level;

    /* Normal sensor reading */
    if (message->level == LEVEL_NORMAL) {
        return SENSOR_RESULT_NORMAL;
    }

    /* Warning sensor reading */
    if (message->level == LEVEL_WARNING) {
        return SENSOR_RESULT_WARNING;
    }

    /* Critical sensor reading */
    if (message->level == LEVEL_CRITICAL) {

        state->critical_counts[section_index]++;

        /* Check whether emergency threshold is reached */
        if (state->critical_counts[section_index] >= critical_limit) {
            return SENSOR_RESULT_EMERGENCY;
        }

        return SENSOR_RESULT_CRITICAL;
    }

    return SENSOR_RESULT_ERROR;
}
