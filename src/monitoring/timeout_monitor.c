#include "supervisor.h"
#include <time.h>

static int valid_stage(ProcessType stage)
{
    return stage >= RECEPTION && stage <= PRESSING;
}

static double seconds_between(struct timespec a, struct timespec b)
{
    return (double)(b.tv_sec - a.tv_sec) +
           (double)(b.tv_nsec - a.tv_nsec) / 1000000000.0;
}

int timeout_monitor_start(SystemState *state, const Message *message)
{
    if (state == NULL || message == NULL || message->type != MSG_STAGE_STARTED ||
        message->batch_id < 0 ||
        !valid_stage(message->source))
        return -1;

    StageTimer *timer = &state->timers[message->source];
    if (timer->active || timer->batch_id == message->batch_id ||
        clock_gettime(CLOCK_MONOTONIC, &timer->started_at) == -1)
        return -1;

    timer->batch_id = message->batch_id;
    timer->paused_seconds = 0.0;
    timer->active = 1;
    return 0;
}

int timeout_monitor_complete(SystemState *state, const Message *message)
{
    if (state == NULL || message == NULL || message->type != MSG_STAGE_COMPLETED ||
        !valid_stage(message->source))
        return -1;

    StageTimer *timer = &state->timers[message->source];
    if (!timer->active || timer->batch_id != message->batch_id)
        return -1;

    timer->active = 0;
    return 0;
}

int timeout_monitor_check(SystemState *state, int batch_timeout,
                          int *overdue_batch_id, ProcessType *overdue_stage)
{
    if (state == NULL || batch_timeout <= 0 ||
        overdue_batch_id == NULL || overdue_stage == NULL)
        return -1;

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
        return -1;

    int any_paused = 0;
    for (int stage = RECEPTION; stage <= PRESSING; stage++) {
        if (state->stage_paused[stage]) {
            any_paused = 1;
            continue;
        }

        const StageTimer *timer = &state->timers[stage];
        if (!timer->active)
            continue;

        int limit = state->stage_timeout[stage];
        double elapsed = seconds_between(timer->started_at, now) - timer->paused_seconds;
        if (elapsed >= limit) {
            *overdue_batch_id = timer->batch_id;
            *overdue_stage = (ProcessType)stage;
            return 1;
        }
    }

    // Cleaning stays paused until Reception finishes replacing the container.
    if (state->stage_paused[CLEANING] &&
        seconds_between(state->paused_since[CLEANING], now) >= state->stage_timeout[RECEPTION]) {
        *overdue_batch_id = -1;
        *overdue_stage = RECEPTION;
        return 1;
    }

    // Also catch stalls before a stage reports STARTED or while a handoff is blocked.
    if (!any_paused && state->injected > state->completed &&
        seconds_between(state->last_progress, now) >= batch_timeout) {
        *overdue_batch_id = -1;
        *overdue_stage = SUPERVISOR;
        return 1;
    }

    return 0;
}

int timeout_monitor_active(const SystemState *state, ProcessType stage)
{
    return state != NULL && valid_stage(stage) && state->timers[stage].active;
}

void timeout_monitor_progress(SystemState *state)
{
    if (state != NULL)
        clock_gettime(CLOCK_MONOTONIC, &state->last_progress);
}

int timeout_monitor_pause(SystemState *state, ProcessType stage)
{
    if (state == NULL || !valid_stage(stage))
        return -1;
    if (state->stage_paused[stage])
        return 0;

    if (clock_gettime(CLOCK_MONOTONIC, &state->paused_since[stage]) == -1)
        return -1;
    state->stage_paused[stage] = 1;
    return 0;
}

int timeout_monitor_resume(SystemState *state, ProcessType stage)
{
    if (state == NULL || !valid_stage(stage))
        return -1;
    if (!state->stage_paused[stage])
        return 0;

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1)
        return -1;

    StageTimer *timer = &state->timers[stage];
    if (timer->active) {
        // A batch that started during the pause only excludes the overlap.
        struct timespec from = state->paused_since[stage];
        if (seconds_between(from, timer->started_at) > 0)
            from = timer->started_at;
        timer->paused_seconds += seconds_between(from, now);
    }

    state->stage_paused[stage] = 0;
    // Restart the stall window. Any remaining pause still suspends the check.
    state->last_progress = now;
    return 0;
}
