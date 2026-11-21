/*
 * test_config.c - TEST ONLY: configuration loader checks.
 *
 * Exit code: 0 = all checks passed, otherwise the number of the failed
 * case. The loader's own messages on stderr are expected for the
 * invalid cases.
 */

#include <stdio.h>
#include <limits.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include "config.h"

#define CHECK(num, cond) \
    do { if (!(cond)) { fprintf(stderr, "test_config: check %d failed (line %d)\n", num, __LINE__); return num; } } while (0)

/* A complete, valid file; invalid cases replace or add one line */
#define GOOD \
    "# comment line\n" \
    "\n" \
    "total_batches = 4\n" \
    "batch_size = 50.5   # trailing comment\n" \
    "stage_time_min = 0.5 0.5 0.5 1 1 1\n" \
    "stage_time_max = 1 1 1 2 3 2\n" \
    "stage_timeout = 5 5 5 8 10 8\n" \
    "temp_warn = 30\n" \
    "temp_crit = 40\n" \
    "pressure_warn = 4\n" \
    "pressure_crit = 6\n" \
    "critical_limit = 3\n" \
    "use_openmp = 1\n"

static char path[] = "/tmp/olive_config_XXXXXX";

/* Write text to the temporary file and load it */
static int load_text(const char *text, Config *cfg)
{
    FILE *f = fopen(path, "w");

    if (f == NULL)
        return -2;
    fputs(text, f);
    fclose(f);
    return config_load(path, cfg);
}

/* GOOD with the line starting with `key` replaced by `line` */
static int load_changed(const char *key, const char *line, Config *cfg)
{
    char text[2048], *p;
    const char *src = GOOD;
    size_t n;

    text[0] = '\0';
    while (*src) {
        n = strcspn(src, "\n") + 1;
        if (strncmp(src, key, strlen(key)) == 0)
            strcat(text, line);
        else
            strncat(text, src, n);
        src += n;
    }
    p = text;
    return load_text(p, cfg);
}

int main(void)
{
    Config c;
    int fd = mkstemp(path);

    if (fd == -1)
        return 99;
    close(fd);

    /* 1: valid file, all values read */
    CHECK(1, load_text(GOOD, &c) == 0);
    CHECK(1, c.total_batches == 4 && c.batch_size == 50.5f && c.use_openmp == 1);
    CHECK(1, c.stage_time_min[0] == 0.5f && c.stage_time_max[MALAXATION] == 3.0f);
    CHECK(1, c.stage_timeout[MALAXATION] == 10 && c.stage_timeout[PRESSING] == 8);
    CHECK(1, c.temp_warn == 30.0f && c.pressure_crit == 6.0f && c.critical_limit == 3);

    /* 2: the shipped default file is valid */
    CHECK(2, config_load("config/machine.txt", &c) == 0);

    /* 3: missing file, missing key, unknown key, duplicate key */
    CHECK(3, config_load("/tmp/no_such_olive_config.txt", &c) == -1);
    CHECK(3, load_changed("use_openmp", "", &c) == -1);
    CHECK(3, load_changed("use_openmp", "use_openmp = 1\ncolour = red\n", &c) == -1);
    CHECK(3, load_changed("use_openmp", "use_openmp = 1\nuse_openmp = 0\n", &c) == -1);
    CHECK(3, load_changed("use_openmp", "use_openmp\n", &c) == -1);

    /* 4: invalid numbers */
    CHECK(4, load_changed("total_batches", "total_batches = ten\n", &c) == -1);
    CHECK(4, load_changed("batch_size", "batch_size = 5x\n", &c) == -1);
    CHECK(4, load_changed("batch_size", "batch_size = nan\n", &c) == -1);
    CHECK(4, load_changed("stage_time_min", "stage_time_min = 1 1 1 1 1\n", &c) == -1);
    CHECK(4, load_changed("stage_time_min", "stage_time_min = 1 1 1 1 1 1 1\n", &c) == -1);
    CHECK(4, load_changed("stage_timeout", "stage_timeout = 5 5 5 8 10 8.5\n", &c) == -1);

    /* 5: invalid ranges and ordering */
    CHECK(5, load_changed("total_batches", "total_batches = 0\n", &c) == -1);
    CHECK(5, load_changed("batch_size", "batch_size = 0\n", &c) == -1);
    CHECK(5, load_changed("stage_time_min", "stage_time_min = 0.5 0.5 5 1 1 1\n", &c) == -1);
    CHECK(5, load_changed("stage_time_min", "stage_time_min = -1 0.5 0.5 1 1 1\n", &c) == -1);
    CHECK(5, load_changed("stage_timeout", "stage_timeout = 5 5 5 8 3 8\n", &c) == -1);
    CHECK(5, load_changed("temp_warn", "temp_warn = 40\n", &c) == -1);
    CHECK(5, load_changed("temp_warn", "temp_warn = -5\n", &c) == -1);
    CHECK(5, load_changed("pressure_warn", "pressure_warn = 7\n", &c) == -1);
    CHECK(5, load_changed("critical_limit", "critical_limit = 0\n", &c) == -1);
    CHECK(5, load_changed("use_openmp", "use_openmp = 2\n", &c) == -1);

    /* 6: the edited copies really change only one line (sanity) */
    CHECK(6, load_changed("use_openmp", "use_openmp = 0\n", &c) == 0 && c.use_openmp == 0);

    CHECK(7, load_changed("total_batches", "total_batches = 4294967297\n", &c) == -1);
    CHECK(7, load_changed("total_batches", "total_batches = 999999999999999999999999\n", &c) == -1);
    CHECK(7, load_changed("total_batches", "total_batches = -999999999999999999999999\n", &c) == -1);
    CHECK(7, load_changed("stage_timeout", "stage_timeout = 5 5 5 8 10 1e30\n", &c) == -1);
    CHECK(7, load_changed("stage_timeout", "stage_timeout = 5 5 5 8 10+8\n", &c) == -1);
    CHECK(7, load_changed("stage_time_min", "stage_time_min = 1+1 1 1 1 1\n", &c) == -1);
    CHECK(7, load_changed("stage_timeout", "stage_timeout = 5.0 5e0 5 8 10 2147483647\n", &c) == 0);
    CHECK(7, c.stage_timeout[PRESSING] == INT_MAX);
    CHECK(7, config_load("config", &c) == -1);

    unlink(path);
    return 0;
}
