/*
 * Malaxation and Pressing, the last two production stages.
 *
 * Malaxation slowly mixes the paste (mass unchanged). Pressing separates
 * the clean mass into oil, vegetable water and pomace. The fractions are
 * illustrative simulation values, not measured industrial yields.
 * Pressing is the last stage: in the application it has no output pipe.
 */
#define _POSIX_C_SOURCE 200809L
#include "worker_common.h"

#define OIL_FRACTION    0.20f
#define WATER_FRACTION  0.45f   /* pomace is the exact remainder */

static int process_batches(ProcessType id, ProcessType previous, int in_fd, int out_fd,
                           int cmd_fd, int report_fd, int sensor_fd, const Config *cfg)
{
    Message ready = worker_message(id, MSG_WORKER_READY, 0);
    Batch batch;
    int processed = 0;
    int result = worker_send_report(report_fd, cmd_fd, &ready);

    while (result == WORKER_OK &&
           (result = worker_receive_batch(in_fd, cmd_fd, previous, &batch)) == WORKER_OK) {
        if ((result = worker_begin_batch(report_fd, cmd_fd, sensor_fd, id, &batch)) != WORKER_OK ||
            (result = worker_wait(worker_processing_time(cfg, id, batch.batch_id), cmd_fd, 0)) != WORKER_OK)
            break;

        if (id == PRESSING) {
            batch.oil = batch.current_quantity * OIL_FRACTION;
            batch.vegetable_water = batch.current_quantity * WATER_FRACTION;
            batch.pomace = batch.current_quantity - batch.oil - batch.vegetable_water;
        }

        if ((result = worker_end_batch(out_fd, report_fd, cmd_fd, sensor_fd, id, &batch)) != WORKER_OK)
            break;
        processed++;
    }
    return worker_finish(id, result, processed, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
}

int malaxation_main(ProcessType id, int in_fd, int out_fd, int cmd_fd,
                    int report_fd, int sensor_fd, const Config *cfg)
{
    if (id != MALAXATION || !cfg || in_fd < 0 || out_fd < 0 || cmd_fd < 0 || report_fd < 0 || sensor_fd < 0)
        return 2;
    return process_batches(MALAXATION, CRUSHING, in_fd, out_fd, cmd_fd, report_fd, sensor_fd, cfg);
}

/* out_fd is -1 in the application; a test may pass a pipe to inspect the
 * finished batches (oil, water, pomace). */
int pressing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd,
                  int report_fd, int sensor_fd, const Config *cfg)
{
    if (id != PRESSING || !cfg || in_fd < 0 || cmd_fd < 0 || report_fd < 0 || sensor_fd < 0)
        return 2;
    return process_batches(PRESSING, MALAXATION, in_fd, out_fd, cmd_fd, report_fd, sensor_fd, cfg);
}
