/* Load and validate the settings before the workers are forked. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>

#include "config.h"

#define LINE_MAX_LEN 256

enum {
    KEY_TOTAL_BATCHES,
    KEY_BATCH_SIZE,
    KEY_CONTAINER_CAPACITY,
    KEY_STAGE_TIME_MIN,
    KEY_STAGE_TIME_MAX,
    KEY_STAGE_TIMEOUT,
    KEY_TEMP_WARN,
    KEY_TEMP_CRIT,
    KEY_PRESSURE_WARN,
    KEY_PRESSURE_CRIT,
    KEY_CRITICAL_LIMIT,
    KEY_USE_OPENMP,
    NUM_KEYS
};

static const char *key_names[NUM_KEYS] = {
    "total_batches", "batch_size", "container_capacity",
    "stage_time_min", "stage_time_max",
    "stage_timeout", "temp_warn", "temp_crit", "pressure_warn",
    "pressure_crit", "critical_limit", "use_openmp"
};

static const char *skip_space(const char *text)
{
    while (isspace((unsigned char) *text))
        text++;
    return text;
}

/* Read one number and advance to its end. */
static int parse_int(const char **text, int *out)
{
    char *end;
    errno = 0;
    long number = strtol(*text, &end, 10);

    if (end == *text || errno == ERANGE || number < INT_MIN || number > INT_MAX ||
        (*end && !isspace((unsigned char) *end)))
        return -1;
    *out = (int) number;
    *text = end;
    return 0;
}

static int parse_float(const char **text, float *out)
{
    char *end;
    float number = strtof(*text, &end);

    if (end == *text || !isfinite(number) || (*end && !isspace((unsigned char) *end)))
        return -1;
    *out = number;
    *text = end;
    return 0;
}

static int parse_list(const char **text, float out[NUM_STAGES])
{
    for (int stage = 0; stage < NUM_STAGES; stage++)
        if (parse_float(text, &out[stage]) == -1)
            return -1;
    return 0;
}

static int parse_timeouts(const char **text, int out[NUM_STAGES])
{
    for (int stage = 0; stage < NUM_STAGES; stage++)
        if (parse_int(text, &out[stage]) == -1)
            return -1;
    return 0;
}

static int set_value(Config *config, int key_index, const char **value)
{
    switch (key_index) {
    case KEY_TOTAL_BATCHES:  return parse_int(value, &config->total_batches);
    case KEY_BATCH_SIZE:     return parse_float(value, &config->batch_size);
    case KEY_CONTAINER_CAPACITY: return parse_float(value, &config->container_capacity);
    case KEY_STAGE_TIME_MIN: return parse_list(value, config->stage_time_min);
    case KEY_STAGE_TIME_MAX: return parse_list(value, config->stage_time_max);
    case KEY_STAGE_TIMEOUT: return parse_timeouts(value, config->stage_timeout);
    case KEY_TEMP_WARN:      return parse_float(value, &config->temp_warn);
    case KEY_TEMP_CRIT:      return parse_float(value, &config->temp_crit);
    case KEY_PRESSURE_WARN:  return parse_float(value, &config->pressure_warn);
    case KEY_PRESSURE_CRIT:  return parse_float(value, &config->pressure_crit);
    case KEY_CRITICAL_LIMIT: return parse_int(value, &config->critical_limit);
    case KEY_USE_OPENMP:     return parse_int(value, &config->use_openmp);
    }
    return -1;
}

static int check_values(const Config *config)
{
    if (config->total_batches < 1 || config->total_batches > MAX_TOTAL_BATCHES) {
        fprintf(stderr, "config: total_batches must be 1..%d\n", MAX_TOTAL_BATCHES);
        return -1;
    }
    if (config->batch_size <= 0 || config->batch_size > MAX_BATCH_SIZE) {
        fprintf(stderr, "config: batch_size must be in (0, %.0f]\n", MAX_BATCH_SIZE);
        return -1;
    }
    if (config->container_capacity < config->batch_size) {
        fprintf(stderr, "config: container_capacity must hold at least one batch\n");
        return -1;
    }
    for (int stage = 0; stage < NUM_STAGES; stage++) {
        if (config->stage_time_min[stage] < 0 ||
            config->stage_time_max[stage] <= 0 ||
            config->stage_time_min[stage] > config->stage_time_max[stage]) {
            fprintf(stderr, "config: stage %d needs 0 <= stage_time_min <= stage_time_max, max > 0\n", stage);
            return -1;
        }
        if (config->stage_timeout[stage] <= config->stage_time_max[stage]) {
            fprintf(stderr, "config: stage %d stage_timeout must be greater than stage_time_max\n", stage);
            return -1;
        }
    }

    if (config->temp_warn < 0 || config->temp_warn >= config->temp_crit) {
        fprintf(stderr, "config: need 0 <= temp_warn < temp_crit\n");
        return -1;
    }
    if (config->pressure_warn < 0 || config->pressure_warn >= config->pressure_crit) {
        fprintf(stderr, "config: need 0 <= pressure_warn < pressure_crit\n");
        return -1;
    }
    if (config->critical_limit < 1) {
        fprintf(stderr, "config: critical_limit must be at least 1\n");
        return -1;
    }
    if (config->use_openmp != 0 && config->use_openmp != 1) {
        fprintf(stderr, "config: use_openmp must be 0 or 1\n");
        return -1;
    }
    return 0;
}

static int parse_line(char *line, int line_number, Config *config, int key_seen[NUM_KEYS])
{
    char *comment = strchr(line, '#');
    if (comment)
        *comment = '\0';

    const char *key = skip_space(line);
    if (!*key)
        return 0;

    char *equals = strchr(line, '=');
    if (!equals) {
        fprintf(stderr, "config: line %d: expected key=value\n", line_number);
        return -1;
    }
    const char *value = equals + 1;
    while (equals > key && isspace((unsigned char) equals[-1]))
        equals--;
    *equals = '\0';

    int key_index = 0;
    while (key_index < NUM_KEYS && strcmp(key, key_names[key_index]) != 0)
        key_index++;

    if (key_index == NUM_KEYS) {
        fprintf(stderr, "config: line %d: unknown key '%s'\n", line_number, key);
        return -1;
    }
    if (key_seen[key_index]) {
        fprintf(stderr, "config: line %d: '%s' given twice\n", line_number, key);
        return -1;
    }
    if (set_value(config, key_index, &value) == -1 || *skip_space(value)) {
        fprintf(stderr, "config: line %d: invalid value for '%s'\n", line_number, key);
        return -1;
    }
    key_seen[key_index] = 1;
    return 0;
}

int config_load(const char *path, Config *config)
{
    char line[LINE_MAX_LEN];
    int key_seen[NUM_KEYS] = {0};
    int line_number = 0;

    memset(config, 0, sizeof(Config));

    FILE *file = fopen(path, "r");
    if (file == NULL) {
        perror(path);
        return -1;
    }

    while (fgets(line, sizeof(line), file) != NULL) {
        line_number++;

        if (strchr(line, '\n') == NULL && !feof(file)) {
            fprintf(stderr, "config: line %d is too long\n", line_number);
            fclose(file);
            return -1;
        }
        if (parse_line(line, line_number, config, key_seen) == -1) {
            fclose(file);
            return -1;
        }
    }
    if (ferror(file)) {
        perror(path);
        fclose(file);
        return -1;
    }
    fclose(file);

    for (int key_index = 0; key_index < NUM_KEYS; key_index++)
        if (!key_seen[key_index]) {
            fprintf(stderr, "config: missing key '%s'\n", key_names[key_index]);
            return -1;
        }

    return check_values(config);
}

//Classifies temperature and pressure readings.
SensorLevel config_sensor_level(const Config *config, float temperature, float pressure)
{
    if (temperature >= config->temp_crit || pressure >= config->pressure_crit)
        return LEVEL_CRITICAL;
    if (temperature >= config->temp_warn || pressure >= config->pressure_warn)
        return LEVEL_WARNING;
    return LEVEL_NORMAL;
}
