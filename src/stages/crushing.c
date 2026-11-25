/*
 * Crushing: olives and pits become paste. For each batch a per-olive
 * calculation (the pit fraction) is spread over 4 threads with OpenMP when
 * use_openmp = 1 and the batch is large enough. OpenMP is optional at
 * compile time (-fopenmp defines _OPENMP). The arithmetic is deterministic
 * per olive; the reduction order can change the last digits, so compare
 * results with a tolerance.
 */
#define _POSIX_C_SOURCE 200809L
#include "worker_common.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
/* Compile-time feature switches. Disabled code is omitted from the binary. */
#ifndef CRUSHING_ENABLE_PARTICLE_MODEL
#define CRUSHING_ENABLE_PARTICLE_MODEL 1
#endif
#ifndef CRUSHING_ENABLE_DIAGNOSTICS
#define CRUSHING_ENABLE_DIAGNOSTICS 0
#endif
#if CRUSHING_ENABLE_PARTICLE_MODEL
/* Stateless deterministic per-olive calculation: no shared rand() state. */
static uint32_t scramble(uint32_t x)
{
    x ^= x >> 16;
    x *= UINT32_C(0x7feb352d);
    x ^= x >> 15;
    x *= UINT32_C(0x846ca68b);
    return x ^ (x >> 16);
}

/* A representative computation, not a physical crushing model. */
static double particle_work(uint32_t batch_id, unsigned int index)
{
    uint32_t x = scramble(batch_id ^ (index + 1u) * UINT32_C(2654435761));
    double fraction = (double)(x & UINT32_C(0xffffff)) / 16777216.0;
    double pit = 0.12 + fraction * 0.10;
    /* A small independent numerical workload per olive. */
    for (int j = 0; j < 12; ++j)
        pit = 0.5 * (pit + (0.12 + fraction * 0.10));
    return pit;
}

/* Public to permit standalone benchmarking with the same algorithm. */
double crushing_compute_pit_fraction(int batch_id, unsigned int count,
                                     int use_parallel, int threads)
{
    double sum = 0.0;
    if (!count) return 0.0;
#ifdef _OPENMP
    if (use_parallel && threads > 0) {
#pragma omp parallel for num_threads(threads) reduction(+:sum) schedule(static)
        for (unsigned int i = 0; i < count; ++i)
            sum += particle_work((uint32_t)batch_id, i);
    } else
#endif
    {
#ifndef _OPENMP
        (void)use_parallel;
        (void)threads;
#endif
        for (unsigned int i = 0; i < count; ++i)
            sum += particle_work((uint32_t)batch_id, i);
    }
    return sum / (double)count;
}
#else
/* No per-particle calculation is compiled when the model is disabled. */
double crushing_compute_pit_fraction(int batch_id, unsigned int count,
                                     int use_parallel, int threads)
{
    (void)batch_id; (void)count; (void)use_parallel; (void)threads;
    return 0.17; /* documented simplified fixed pit fraction */
}
#endif /* CRUSHING_ENABLE_PARTICLE_MODEL */

#define OLIVES_PER_KG    250     /* about 4 g per olive (config limits batch_size) */
#define PARALLEL_OLIVES  5000u   /* smaller batches: OpenMP start-up costs more */

int crushing_main(ProcessType id, int in_fd, int out_fd, int cmd_fd,
                  int report_fd, int sensor_fd, const Config *cfg)
{
    if (id != CRUSHING || !cfg || in_fd < 0 || out_fd < 0 || cmd_fd < 0 || report_fd < 0 || sensor_fd < 0)
        return 2;

    Message ready = worker_message(CRUSHING, MSG_WORKER_READY, 0);
    Batch batch;
    int crushed = 0;
    int result = worker_send_report(report_fd, cmd_fd, &ready);

    while (result == WORKER_OK &&
           (result = worker_receive_batch(in_fd, cmd_fd, WASHING, &batch)) == WORKER_OK) {
        if ((result = worker_begin_batch(report_fd, cmd_fd, sensor_fd, CRUSHING, &batch)) != WORKER_OK)
            break;

        double olive_count = fmax(1.0, (double) batch.current_quantity * OLIVES_PER_KG);
        if (olive_count > 10000000.0) {     /* impossible after config checks */
            result = WORKER_FAIL;
            break;
        }
        unsigned int olives = (unsigned int) olive_count;
        int parallel = cfg->use_openmp && olives >= PARALLEL_OLIVES;
        double pit_fraction = crushing_compute_pit_fraction(batch.batch_id, olives, parallel, 4);
        if (!isfinite(pit_fraction) || pit_fraction < 0.0 || pit_fraction > 1.0) {
            result = WORKER_FAIL;
            break;
        }
#if defined(DEBUG) || CRUSHING_ENABLE_DIAGNOSTICS
        fprintf(stderr, "[CRUSHING] batch=%d olives=%u pit_fraction=%.6f\n",
                batch.batch_id, olives, pit_fraction);
#endif

        if ((result = worker_wait(worker_processing_time(cfg, CRUSHING, batch.batch_id), cmd_fd, 0)) != WORKER_OK ||
            (result = worker_end_batch(out_fd, report_fd, cmd_fd, sensor_fd, CRUSHING, &batch)) != WORKER_OK)
            break;
        crushed++;
    }
    return worker_finish(CRUSHING, result, crushed, in_fd, out_fd, cmd_fd, report_fd, sensor_fd);
}
