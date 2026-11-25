/*
 * Washing: rinses the cleaned olives and removes 1% of the remaining mass
 * as soil. Wash water is not part of the dry-mass accounting.
 */
#define _POSIX_C_SOURCE 200809L
#include "worker_common.h"

int washing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd,
                 int report_fd, int sensor_fd, const Config *cfg)
{
    if (id != WASHING || !cfg || in_fd < 0 || out_fd < 0 || cmd_fd < 0 || report_fd < 0 || sensor_fd < 0)
        return 2;

    Message ready = worker_message(WASHING, MSG_WORKER_READY, 0);
    Batch batch;
    int washed = 0;
    int result = worker_send_report(report_fd, cmd_fd, &ready);

    while (result == WORKER_OK &&
           (result = worker_receive_batch(in_fd, cmd_fd, CLEANING, &batch)) == WORKER_OK) {
        if ((result = worker_begin_batch(report_fd, cmd_fd, sensor_fd, WASHING, &batch)) != WORKER_OK ||
            (result = worker_wait(worker_processing_time(cfg, WASHING, batch.batch_id), cmd_fd, 0)) != WORKER_OK)
            break;

        float soil = batch.current_quantity * 0.01f;
        batch.removed_soil += soil;
        batch.current_quantity -= soil;

        if ((result = worker_end_batch(out_fd, report_fd, cmd_fd, sensor_fd, WASHING, &batch)) != WORKER_OK)
            break;
        washed++;
    }
    return worker_finish(WASHING, result, washed, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
}
