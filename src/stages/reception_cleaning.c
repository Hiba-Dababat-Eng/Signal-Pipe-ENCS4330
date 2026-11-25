/*
 * Reception and Cleaning, the first two production stages.
 *
 * Reception empties containers of olives onto the conveyor, one batch at a
 * time. When a container is empty it reports CONVEYOR_STOPPED (the
 * Supervisor pauses Cleaning), replaces the container, and reports
 * CONVEYOR_STARTED (Cleaning resumes). Cleaning blows away 2% debris.
 */
#define _POSIX_C_SOURCE 200809L
#include "worker_common.h"

static int report_conveyor(int report_fd, int cmd_fd, MessageType type, float kg_left)
{
    Message report = worker_message(RECEPTION, type, 0);

    report.quantity = kg_left;
    return worker_send_report(report_fd, cmd_fd, &report);
}

/* Admit one batch and put it on the conveyor. Admission is reported first,
 * so no downstream report can overtake the Supervisor's batch accounting.
 * A graceful shutdown never interrupts an admitted batch. */
static int load_batch(int out_fd, int cmd_fd, int report_fd, int sensor_fd, const Config *cfg, int batch_id)
{
    Batch batch = { .batch_id = batch_id, .original_quantity = cfg->batch_size,
                    .current_quantity = cfg->batch_size,
                    .current_stage = RECEPTION };
    Message admitted = worker_message(RECEPTION, MSG_BATCH_RECEIVED, batch_id);
    int result;

    admitted.quantity = cfg->batch_size;
    if ((result = worker_send_report(report_fd, cmd_fd, &admitted)) != WORKER_OK ||
        (result = worker_begin_batch(report_fd, cmd_fd, sensor_fd, RECEPTION, &batch)) != WORKER_OK ||
        (result = worker_wait(worker_processing_time(cfg, RECEPTION, batch_id), cmd_fd, 0)) != WORKER_OK)
        return result;
    return worker_end_batch(out_fd, report_fd, cmd_fd, sensor_fd, RECEPTION, &batch);
}

int reception_main(ProcessType id, int in_fd, int out_fd, int cmd_fd,
                   int report_fd, int sensor_fd, const Config *cfg)
{
    (void) in_fd;
    if (id != RECEPTION || !cfg || out_fd < 0 || cmd_fd < 0 || report_fd < 0 || sensor_fd < 0)
        return 2;

    Message ready = worker_message(RECEPTION, MSG_WORKER_READY, 0);
    int injected = 0;
    float container_kg = cfg->container_capacity;
    int result = worker_send_report(report_fd, cmd_fd, &ready);

    /* Startup release: Reception starts paused until every child is ready */
    if (result == WORKER_OK)
        result = worker_wait(0.0, cmd_fd, 1);
    if (result == WORKER_OK && !worker_shutdown_requested())
        result = report_conveyor(report_fd, cmd_fd, MSG_CONVEYOR_STARTED, container_kg);

    for (int batch_id = 1; result == WORKER_OK && batch_id <= cfg->total_batches; batch_id++) {
        result = worker_check_commands(cmd_fd);
        if (result != WORKER_OK || worker_shutdown_requested())
            break;                          /* admit nothing new */
        if (container_kg < cfg->batch_size) {
            /* Empty container: the conveyor stops while it is replaced.
             * A graceful shutdown may end the replacement early. */
            result = report_conveyor(report_fd, cmd_fd, MSG_CONVEYOR_STOPPED, container_kg);
            if (result == WORKER_OK)
                result = worker_wait(cfg->stage_time_max[RECEPTION], cmd_fd, 1);
            if (result != WORKER_OK || worker_shutdown_requested())
                break;
            container_kg = cfg->container_capacity;
            result = report_conveyor(report_fd, cmd_fd, MSG_CONVEYOR_STARTED, container_kg);
            if (result != WORKER_OK)
                break;
        }
        injected++;                         /* admitted, even if sending fails */
        container_kg -= cfg->batch_size;
        result = load_batch(out_fd, cmd_fd, report_fd, sensor_fd, cfg, batch_id);
    }

    if (result == WORKER_OK) {
        Message end = worker_message(RECEPTION, MSG_END_OF_INPUT, 0);
        end.count = injected;
        result = worker_send_report(report_fd, cmd_fd, &end);
    }
    if (result == WORKER_OK)
        result = report_conveyor(report_fd, cmd_fd, MSG_CONVEYOR_STOPPED, 0.0f);
    return worker_finish(RECEPTION, result, injected, -1, out_fd, cmd_fd, report_fd, sensor_fd);
}

int cleaning_main(ProcessType id, int in_fd, int out_fd, int cmd_fd,
                  int report_fd, int sensor_fd, const Config *cfg)
{
    if (id != CLEANING || !cfg || in_fd < 0 || out_fd < 0 || cmd_fd < 0 || report_fd < 0 || sensor_fd < 0)
        return 2;

    Message ready = worker_message(CLEANING, MSG_WORKER_READY, 0);
    Batch batch;
    int cleaned = 0;
    int result = worker_send_report(report_fd, cmd_fd, &ready);

    while (result == WORKER_OK &&
           (result = worker_receive_batch(in_fd, cmd_fd, RECEPTION, &batch)) == WORKER_OK) {
        if ((result = worker_begin_batch(report_fd, cmd_fd, sensor_fd, CLEANING, &batch)) != WORKER_OK ||
            (result = worker_wait(worker_processing_time(cfg, CLEANING, batch.batch_id), cmd_fd, 0)) != WORKER_OK)
            break;

        /* The air blower removes 2% of the incoming mass as debris */
        float debris = batch.current_quantity * 0.02f;
        batch.removed_debris += debris;
        batch.current_quantity -= debris;

        if ((result = worker_end_batch(out_fd, report_fd, cmd_fd, sensor_fd, CLEANING, &batch)) != WORKER_OK)
            break;
        cleaned++;
    }
    return worker_finish(CLEANING, result, cleaned, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
}
