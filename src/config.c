/*
 * config.c - Member 1: load the user-defined values (key = value file).
 *
 * The file is read once by the Supervisor before any fork(), so every
 * child inherits the same Config. Any problem stops the program: there
 * are no silent default values.
 * Only standard C is used: fopen, fgets, sscanf, strtol/strtof.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>                       /* isfinite(): reject nan / inf */

#include "config.h"

#define LINE_MAX_LEN 256

/* The keys that must each appear exactly once.
 * The KEY_ constants are the positions in key_names[]. */
enum {
    KEY_TOTAL_BATCHES,
    KEY_BATCH_SIZE,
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
    "total_batches", "batch_size", "stage_time_min", "stage_time_max",
    "stage_timeout", "temp_warn", "temp_crit", "pressure_warn",
    "pressure_crit", "critical_limit", "use_openmp"
};

/* 1 if text contains nothing but spaces */
static int only_spaces(const char *text)
{
    while (isspace((unsigned char) *text))
        text++;
    return *text == '\0';
}

/* Whole text must be one integer. Returns 0, or -1 if it is not. */
static int parse_int(const char *text, int *out)
{
    char *end;
    errno = 0;
    long number = strtol(text, &end, 10);

    if (errno == ERANGE || number < INT_MIN || number > INT_MAX ||
        end == text || !only_spaces(end))
        return -1;
    *out = (int) number;
    return 0;
}

/* Whole text must be one finite number. Returns 0, or -1 if it is not. */
static int parse_float(const char *text, float *out)
{
    char *end;
    float number = strtof(text, &end);

    if (end == text || !only_spaces(end) || !isfinite(number))
        return -1;
    *out = number;
    return 0;
}

/* Exactly NUM_STAGES numbers separated by spaces, one per stage in
 * pipeline order. Returns 0, or -1 for a wrong count or a bad number. */
static int parse_list(const char *text, float out[NUM_STAGES])
{
    char *end;
    int stage;

    for (stage = 0; stage < NUM_STAGES; stage++) {
        out[stage] = strtof(text, &end);
        if (end == text || !isfinite(out[stage]) ||
            (*end != '\0' && !isspace((unsigned char) *end)))
            return -1;
        text = end;
    }
    return only_spaces(text) ? 0 : -1;
}

/* Timeout tokens may use decimal or exponent notation for whole seconds. */
static int parse_timeouts(const char *text, int out[NUM_STAGES])
{
    for (int stage = 0; stage < NUM_STAGES; stage++) {
        char *end;
        errno = 0;
        long double seconds = strtold(text, &end);

        if (end == text || errno == ERANGE || !isfinite(seconds) ||
            seconds < INT_MIN || seconds > INT_MAX ||
            (*end != '\0' && !isspace((unsigned char) *end)))
            return -1;
        if (seconds != (int) seconds)
            return -1;
        out[stage] = (int) seconds;
        text = end;
    }
    return only_spaces(text) ? 0 : -1;
}

/* Convert the value text of one key and store it in config.
 * Returns 0, or -1 if the value is not a valid number (or list). */
static int set_value(Config *config, int key_index, const char *value)
{
    switch (key_index) {
    case KEY_TOTAL_BATCHES:  return parse_int(value, &config->total_batches);
    case KEY_BATCH_SIZE:     return parse_float(value, &config->batch_size);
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

/* Ranges and ordering, checked after all keys are read.
 * Returns 0, or -1 with the reason printed. */
static int check_values(const Config *config)
{
    int stage;

    if (config->total_batches < 1) {
        fprintf(stderr, "config: total_batches must be at least 1\n");
        return -1;
    }
    if (config->batch_size <= 0) {
        fprintf(stderr, "config: batch_size must be positive\n");
        return -1;
    }
    for (stage = 0; stage < NUM_STAGES; stage++) {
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
    /* Not negative: SENSOR_NO_READING (-1) must never be a real value */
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

/*
 * Handle one line of the file: drop a '#' comment, skip an empty line,
 * otherwise split "key = value", find the key, refuse unknown or repeated
 * keys, and store the value. key_seen[] remembers which keys were found.
 * Returns 0 (line accepted or empty), or -1 with the reason printed.
 */
static int parse_line(char *line, int line_number, Config *config, int key_seen[NUM_KEYS])
{
    char key[64], value[LINE_MAX_LEN];
    char *comment_start;
    int key_index;

    comment_start = strchr(line, '#');
    if (comment_start != NULL)
        *comment_start = '\0';
    if (only_spaces(line))
        return 0;

    if (sscanf(line, " %63[^= \t] = %255[^\n]", key, value) != 2) {
        fprintf(stderr, "config: line %d: expected key=value\n", line_number);
        return -1;
    }

    for (key_index = 0; key_index < NUM_KEYS; key_index++)
        if (strcmp(key, key_names[key_index]) == 0)
            break;

    if (key_index == NUM_KEYS) {
        fprintf(stderr, "config: line %d: unknown key '%s'\n", line_number, key);
        return -1;
    }
    if (key_seen[key_index]) {
        fprintf(stderr, "config: line %d: '%s' given twice\n", line_number, key);
        return -1;
    }
    if (set_value(config, key_index, value) == -1) {
        fprintf(stderr, "config: line %d: invalid value for '%s'\n", line_number, key);
        return -1;
    }
    key_seen[key_index] = 1;
    return 0;
}

/*
 * Read the whole file into *config and validate it.
 * Returns 0, or -1 after printing why (the program must then stop).
 */
int config_load(const char *path, Config *config)
{
    FILE *file;
    char line[LINE_MAX_LEN];
    int key_seen[NUM_KEYS] = {0};
    int line_number = 0;
    int key_index;

    memset(config, 0, sizeof(Config));

    file = fopen(path, "r");
    if (file == NULL) {
        perror(path);
        return -1;
    }

    while (fgets(line, sizeof(line), file) != NULL) {
        line_number++;

        /* No '\n' and not at the end of the file: the line did not fit */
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

    for (key_index = 0; key_index < NUM_KEYS; key_index++)
        if (!key_seen[key_index]) {
            fprintf(stderr, "config: missing key '%s'\n", key_names[key_index]);
            return -1;
        }

    return check_values(config);
}
