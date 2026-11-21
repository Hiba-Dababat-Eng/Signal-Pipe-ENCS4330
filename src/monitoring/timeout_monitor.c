
#include "supervisor.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Check whether a process is a production stage */
static int valid_stage(ProcessType stage)
{
    return stage >= RECEPTION && stage <= PRESSING;
}

/* Seconds from time a to time b */
static double seconds_between(struct timespec a, struct timespec b)
{
    return (double)(b.tv_sec - a.tv_sec) +
           (double)(b.tv_nsec - a.tv_nsec) / 1000000000.0;
}

/* Find an active timer for a batch and stage */
static int find_timer(
    const SystemState *state,
    int batch_id,
    ProcessType stage
)
{
    for (int i = 0; i < state->timer_count; i++) {
        if (state->timers[i].batch_id == batch_id &&
            state->timers[i].stage == stage) {
            return i;
        }
    }

    return -1;
}

/* Start timing a batch when a stage begins */
int timeout_monitor_start(
    SystemState *state,
    const Message *message
)
{
    if (state == NULL || message == NULL) {
        return -1;
    }

    if (message->type != MSG_STAGE_STARTED ||
        !valid_stage(message->source)) {
        return -1;
    }

    if (find_timer(state, message->batch_id, message->source) >= 0) {
        return -1;
    }

    /* Expand timer array if necessary */
    if (state->timer_count >= state->timer_capacity) {

        int new_capacity =
            (state->timer_capacity == 0)
            ? 8
            : state->timer_capacity * 2;

        StageTimer *new_timers = realloc(
            state->timers,
            new_capacity * sizeof(StageTimer)
        );

        if (new_timers == NULL) {
            return -1;
        }

        state->timers = new_timers;
        state->timer_capacity = new_capacity;
    }

    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return -1;
    }

    StageTimer *timer = &state->timers[state->timer_count];

    timer->batch_id = message->batch_id;
    timer->stage = message->source;
    timer->started_at = now;
    timer->active = 1;
    timer->paused_seconds = 0.0;

    state->timer_count++;

    return 0;
}

/* Stop timing after a stage completes */
int timeout_monitor_complete(
    SystemState *state,
    const Message *message
)
{
    if (state == NULL || message == NULL) {
        return -1;
    }

    if (message->type != MSG_STAGE_COMPLETED ||
        !valid_stage(message->source)) {
        return -1;
    }

    int index = find_timer(
        state,
        message->batch_id,
        message->source
    );

    if (index < 0) {
        return -1;
    }

    /* Keep only active timers, in start order for timeout reporting. */
    state->timer_count--;
    memmove(&state->timers[index], &state->timers[index + 1],
            (size_t) (state->timer_count - index) * sizeof(*state->timers));

    return 0;
}

/* Check active timers for timeout */
int timeout_monitor_check(
    SystemState *state,
    int batch_timeout,
    int *overdue_batch_id,
    ProcessType *overdue_stage
)
{
    if (state == NULL ||
        batch_timeout <= 0 ||
        overdue_batch_id == NULL ||
        overdue_stage == NULL) {
        return -1;
    }

    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return -1;
    }

    for (int i = 0; i < state->timer_count; i++) {

        StageTimer *timer = &state->timers[i];

        /* A paused stage cannot time out */
        if (state->stage_paused[timer->stage]) {
            continue;
        }

        /* Active processing time = total time - intentional pauses */
        double elapsed =
            seconds_between(timer->started_at, now) - timer->paused_seconds;

        /* Per-stage limit, or the single batch_timeout if none is set */
        int limit = state->stage_timeout[timer->stage] > 0
                    ? state->stage_timeout[timer->stage]
                    : batch_timeout;

        if (elapsed >= limit) {

            *overdue_batch_id = timer->batch_id;
            *overdue_stage = timer->stage;

            return 1;
        }
    }

    return 0;
}

/* Record the start of an intentional pause of a stage */
int timeout_monitor_pause(
    SystemState *state,
    ProcessType stage
)
{
    if (state == NULL || !valid_stage(stage)) {
        return -1;
    }

    if (state->stage_paused[stage]) {
        return 0;                       /* already paused */
    }

    if (clock_gettime(CLOCK_MONOTONIC, &state->paused_since[stage]) == -1) {
        return -1;
    }

    state->stage_paused[stage] = 1;

    return 0;
}

/*
 * End an intentional pause: add the paused time to every active timer
 * of the stage. A timer started during the pause only gets the part
 * after its own start. Works for any number of pause/resume cycles.
 */
int timeout_monitor_resume(
    SystemState *state,
    ProcessType stage
)
{
    if (state == NULL || !valid_stage(stage)) {
        return -1;
    }

    if (!state->stage_paused[stage]) {
        return 0;                       /* not paused */
    }

    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return -1;
    }

    for (int i = 0; i < state->timer_count; i++) {

        StageTimer *timer = &state->timers[i];

        if (timer->stage != stage) {
            continue;
        }

        /* Pause counted from the later of: pause start, timer start */
        struct timespec from = state->paused_since[stage];

        if (seconds_between(from, timer->started_at) > 0) {
            from = timer->started_at;
        }

        timer->paused_seconds += seconds_between(from, now);
    }

    state->stage_paused[stage] = 0;

    return 0;
}
