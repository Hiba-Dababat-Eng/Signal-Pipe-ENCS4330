/*
 * worker_common.c - helpers shared by the six production stages.
 *
 * Commands, nonblocking send retries, pause-aware waits, batch input,
 * sensor samples and the end-of-stage order live here once, so each stage
 * file only shows what that stage does to a batch.
 */
#define _POSIX_C_SOURCE 200809L
#include "worker_common.h"
#include "ipc.h"
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define SENSOR_SEND_SECONDS 2.0
#define RETRY_POLL_MS 50    /* wake-up period while waiting for a pipe or input */

static int shutdown_received;   /* CMD_SHUTDOWN seen: admit no new work */

static double now_seconds(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

Message worker_message(ProcessType id, MessageType type, int batch_id)
{
    return (Message) { .type = type, .source = id, .batch_id = batch_id };
}

int worker_check_commands(int cmd_fd)
{
    for (;;) {
        struct pollfd watched = { .fd = cmd_fd, .events = POLLIN };
        CommandType command;
        int result = poll(&watched, 1, 0);

        if (result == -1)
            return errno == EINTR ? WORKER_OK : WORKER_FAIL;
        if (result == 0)
            return WORKER_OK;
        result = ipc_recv_command(cmd_fd, &command);
        if (result == IPC_NONE)
            return WORKER_OK;
        if (result == IPC_EOF)
            return WORKER_STOP;             /* Supervisor gone: stop safely */
        if (result != IPC_OK)
            return WORKER_FAIL;
        if (command == CMD_STOP)
            return WORKER_STOP;
        shutdown_received = 1;              /* graceful: remember, keep working */
    }
}

int worker_shutdown_requested(void)
{
    return shutdown_received;
}

typedef enum { SEND_REPORT, SEND_BATCH, SEND_SENSOR } RecordType;

/* Keep one pending record. Sensor delivery has a deadline so a stalled
 * QC reader cannot hold the pipeline indefinitely. */
static int send_record(int fd, int cmd_fd, const void *record, RecordType type)
{
    double deadline = type == SEND_SENSOR ? now_seconds() + SENSOR_SEND_SECONDS : 0;

    for (;;) {
        int result = worker_check_commands(cmd_fd);
        if (result != WORKER_OK)
            return result;
        if (type == SEND_SENSOR && now_seconds() >= deadline)
            return WORKER_FAIL;

        switch (type) {
        case SEND_REPORT: result = ipc_send_report(fd, record); break;
        case SEND_BATCH:  result = ipc_send_batch(fd, record);  break;
        case SEND_SENSOR: result = ipc_send_sensor(fd, record); break;
        }

        if (result == IPC_OK)
            return WORKER_OK;
        if (result != IPC_NONE)
            return WORKER_FAIL;

        struct pollfd watched[2] = {
            { .fd = fd, .events = POLLOUT },
            { .fd = cmd_fd, .events = POLLIN }
        };
        if (poll(watched, 2, RETRY_POLL_MS) == -1 && errno != EINTR)
            return WORKER_FAIL;
    }
}

int worker_send_report(int report_fd, int cmd_fd, const Message *message)
{
    return send_record(report_fd, cmd_fd, message, SEND_REPORT);
}

static int report_stage(int report_fd, int cmd_fd, ProcessType id,
                        MessageType type, const Batch *batch)
{
    Message report = worker_message(id, type, batch->batch_id);

    report.quantity = batch->current_quantity;
    report.oil = batch->oil;                /* zero before Pressing */
    report.vegetable_water = batch->vegetable_water;
    report.pomace = batch->pomace;
    return worker_send_report(report_fd, cmd_fd, &report);
}

static int send_sensor(int sensor_fd, int cmd_fd, ProcessType id,
                       int batch_id, int completed)
{
    /* Typical working values of each section, below the default warning
     * thresholds (30 C, 4 bar). A small batch-dependent drift and the
     * start/end phase make the readings change; they are not hardware data. */
    static const float base_temperature[NUM_STAGES] = {
        22.5f, 24.0f, 25.0f, 27.0f, 27.5f, 26.0f
    };
    static const float base_pressure[NUM_STAGES] = {
        1.0f, 1.6f, 2.0f, 2.6f, 2.8f, 3.2f
    };
    SensorMessage sensor = { .stage = id, .batch_id = batch_id };
    unsigned drift = (unsigned) batch_id * 31u + (unsigned) id * 7u;

    sensor.temperature = base_temperature[id] + (float) (drift % 9u) * 0.14f +
                         (completed ? 0.5f : 0.0f);
    sensor.pressure = base_pressure[id] + (float) (drift % 5u) * 0.06f;
#ifdef SENSOR_FAULT_STAGE
    /* Test builds only (see Makefile): an overheated end-of-batch reading
     * of one stage, for every batch or only for SENSOR_FAULT_BATCH. */
    if (id == SENSOR_FAULT_STAGE && completed &&
        (SENSOR_FAULT_BATCH == 0 || batch_id == SENSOR_FAULT_BATCH))
        sensor.temperature = 100.0f;
#endif
    int result = send_record(sensor_fd, cmd_fd, &sensor, SEND_SENSOR);
    if (result == WORKER_FAIL)
        fprintf(stderr, "stage %d batch %d: sensor delivery to QC failed\n", id + 1, batch_id);
    return result;
}

int worker_begin_batch(int report_fd, int cmd_fd, int sensor_fd, ProcessType id, const Batch *batch)
{
    int result = report_stage(report_fd, cmd_fd, id, MSG_STAGE_STARTED, batch);

    if (result != WORKER_OK)
        return result;
    return send_sensor(sensor_fd, cmd_fd, id, batch->batch_id, 0);
}

int worker_end_batch(int out_fd, int report_fd, int cmd_fd, int sensor_fd, ProcessType id, Batch *batch)
{
    batch->current_stage = id;

    // Stop the processing timer before waiting for a downstream handoff.
    int result = report_stage(report_fd, cmd_fd, id, MSG_STAGE_COMPLETED, batch);
    if (result == WORKER_OK && out_fd >= 0)
        result = send_record(out_fd, cmd_fd, batch, SEND_BATCH);
    if (result != WORKER_OK)
        return result;
    return send_sensor(sensor_fd, cmd_fd, id, batch->batch_id, 1);
}

double worker_processing_time(const Config *cfg, ProcessType id, int batch_id)
{
    double low = cfg->stage_time_min[id], high = cfg->stage_time_max[id];
    unsigned key = (unsigned) batch_id * 2654435761u + (unsigned) id;

    return low + (high - low) * ((key % 1000u) / 999.0);
}

int worker_wait(double seconds, int cmd_fd, int shutdown_ends_wait)
{
    while (seconds > 0 || pause_requested) {
        int result = worker_check_commands(cmd_fd);
        if (result != WORKER_OK)
            return result;
        if (shutdown_ends_wait && shutdown_received)
            return WORKER_OK;

        int paused = pause_requested;
        double before = now_seconds();
        struct pollfd watched = { .fd = cmd_fd, .events = POLLIN };
        if (poll(&watched, 1, 20) == -1 && errno != EINTR)
            return WORKER_FAIL;
        /* A pause signal may arrive during poll: then nothing is counted */
        if (!paused && !pause_requested)
            seconds -= now_seconds() - before;
    }
    return WORKER_OK;
}

static int batch_is_valid(const Batch *batch, ProcessType previous)
{
    return batch->batch_id > 0 && batch->current_stage == previous &&
           isfinite(batch->current_quantity) && isfinite(batch->original_quantity) &&
           batch->current_quantity > 0 &&
           batch->original_quantity >= batch->current_quantity;
}

int worker_receive_batch(int in_fd, int cmd_fd, ProcessType previous, Batch *batch)
{
    for (;;) {
        int result = worker_check_commands(cmd_fd);
        if (result != WORKER_OK)
            return result;

        /* While paused the input is not watched, so no batch is taken */
        struct pollfd watched[2] = {
            { .fd = pause_requested ? -1 : in_fd, .events = POLLIN },
            { .fd = cmd_fd, .events = POLLIN }
        };
        if (poll(watched, 2, RETRY_POLL_MS) == -1) {
            if (errno == EINTR)
                continue;
            return WORKER_FAIL;
        }
        if (pause_requested || !(watched[0].revents & (POLLIN | POLLHUP | POLLERR)))
            continue;

        result = ipc_recv_batch(in_fd, batch);
        if (result == IPC_EOF)
            return WORKER_END;
        if (result != IPC_OK || !batch_is_valid(batch, previous))
            return WORKER_FAIL;
        return WORKER_OK;
    }
}

int worker_finish(ProcessType id, int result, int count,
                  int in_fd, int out_fd, int cmd_fd, int report_fd, int sensor_fd)
{
    if (result == WORKER_OK || result == WORKER_END) {
        Message finished = worker_message(id, MSG_WORKER_FINISHED, 0);
        finished.count = count;
        result = worker_send_report(report_fd, cmd_fd, &finished);
    }
    if (result < 0) {
        /* One attempt only: the nonzero exit status is the authoritative
         * evidence, so a full report pipe must not delay the exit. */
        Message error = worker_message(id, MSG_ERROR, 0);
        (void) ipc_send_report(report_fd, &error);
    }
    /* FINISHED must precede EOF for both downstream readers. */
    close(sensor_fd);
    if (in_fd >= 0)
        close(in_fd);
    if (out_fd >= 0)
        close(out_fd);
    return result < 0 ? 1 : 0;
}
