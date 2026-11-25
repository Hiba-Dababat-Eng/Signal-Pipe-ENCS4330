/*
 * QC classifies each stage's samples and reports them to the Supervisor.
 * EOF follows the last production writer. SIGTERM stops QC in an emergency.
 */
#define _POSIX_C_SOURCE 200809L
#include "process_manager.h"
#include "ipc.h"
#include <errno.h>
#include <math.h>
#include <poll.h>

/* Send one report, retrying while the report pipe is full */
static int qc_send(int report_fd, const Message *message)
{
    for (;;) {
        int result = ipc_send_report(report_fd, message);

        if (result == IPC_OK)
            return 0;
        if (result != IPC_NONE)
            return -1;

        struct pollfd watched = { .fd = report_fd, .events = POLLOUT };
        if (poll(&watched, 1, -1) == -1 && errno != EINTR)
            return -1;
    }
}

int quality_control_main(int sensor_fd, int report_fd, const Config *cfg)
{
    if (!cfg || sensor_fd < 0 || report_fd < 0)
        return 2;

    Message status = { .type = MSG_WORKER_READY, .source = QUALITY_CONTROL };
    if (qc_send(report_fd, &status) != 0)
        return 1;

    struct pollfd watched = { .fd = sensor_fd, .events = POLLIN };
    for (;;) {
        if (poll(&watched, 1, -1) == -1) {
            if (errno == EINTR)
                continue;
            break;
        }

        SensorMessage observed;
        int received = ipc_recv_sensor(sensor_fd, &observed);
        if (received == IPC_NONE)
            continue;
        if (received == IPC_EOF) {
            status.type = MSG_WORKER_FINISHED;
            return qc_send(report_fd, &status) == 0 ? 0 : 1;
        }
        if (received != IPC_OK || observed.stage < RECEPTION || observed.stage > PRESSING ||
            observed.batch_id <= 0 || !isfinite(observed.temperature) || !isfinite(observed.pressure))
            break;

        Message classified = {
            .type = MSG_SENSOR_UPDATE,
            .source = QUALITY_CONTROL,
            .batch_id = observed.batch_id,
            .temperature = observed.temperature,
            .pressure = observed.pressure,
            .level = config_sensor_level(cfg, observed.temperature, observed.pressure),
            .count = observed.stage + 1
        };
        if (qc_send(report_fd, &classified) != 0)
            return 1;
    }

    status.type = MSG_ERROR;
    (void) ipc_send_report(report_fd, &status);
    return 1;
}
