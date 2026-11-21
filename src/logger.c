/*
 * logger.c - Member 1: the Supervisor's event log (logs/events.log).
 *
 * Every line has the format required by the project:
 *     [HH:MM:SS] [source] [event] [details]
 * Only the Supervisor writes the log. It is opened AFTER the children are
 * forked, so no child ever holds a copy of the log file.
 */

#include <stdio.h>
#include <time.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "supervisor.h"

static int log_failed;
static FILE *log_file = NULL;           /* NULL while the log is not open */

/* Create the log's immediate parent, such as logs/ on a fresh checkout. */
static int ensure_log_directory(const char *path)
{
    const char *separator = strrchr(path, '/');
    if (separator == NULL || separator == path)
        return 0;

    char *directory = strndup(path, (size_t) (separator - path));
    if (directory == NULL) {
        perror("log directory");
        return -1;
    }
    int result = mkdir(directory, 0777);
    if (result == -1 && errno == EEXIST)
        result = 0; /* fopen will report a non-directory or inaccessible path. */
    if (result == -1)
        perror(directory);
    free(directory);
    return result;
}

/*
 * Open (and empty) the log file for this run.
 * Returns 0, or -1 if the file cannot be created (reason printed).
 */
int log_open(const char *path)
{
    log_failed = 0;
    if (ensure_log_directory(path) == -1)
        return -1;
    log_file = fopen(path, "w");        /* "w": a new log for every run */
    if (log_file == NULL) {
        perror(path);
        return -1;
    }
    return 0;
}

/*
 * Write one event line. Does nothing if the log is not open, so it is
 * safe to call during startup failures.
 */
void log_event(const char *source, const char *event, const char *details)
{
    time_t now;
    struct tm *local_time;

    if (log_file == NULL || log_failed)
        return;

    now = time(NULL);
    local_time = localtime(&now);
    if (local_time == NULL) {
        perror("event log time");
        log_failed = 1;
        return;
    }
    if (fprintf(log_file, "[%02d:%02d:%02d] [%s] [%s] [%s]\n",
                local_time->tm_hour, local_time->tm_min, local_time->tm_sec,
                source, event, details) < 0 || fflush(log_file) == EOF) {
        perror("event log write");
        log_failed = 1;
    }
}

int log_close(void)
{
    if (log_file != NULL) {
        if (fclose(log_file) == EOF) {
            if (!log_failed)
                perror("event log close");
            log_failed = 1;
        }
        log_file = NULL;
    }
    return log_failed ? -1 : 0;
}
