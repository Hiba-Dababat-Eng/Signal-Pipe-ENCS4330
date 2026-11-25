#include "supervisor.h"

#include <sys/wait.h>

static SupervisorAction make_action(SupervisorActionType type, ProcessType target)
{
    return (SupervisorAction) { .type = type, .target = target };
}

static SupervisorAction emergency_stop(SystemState *state, ProcessType target)
{
    state->mode = SYSTEM_EMERGENCY;
    state->shutting_down = 1;
    return make_action(ACTION_EMERGENCY_STOP, target);
}

static SupervisorAction worker_failed(SystemState *state, ProcessType worker)
{
    system_state_update_worker(state, worker, MS_ERROR);
    return emergency_stop(state, worker);
}

static int is_final(MachineState state)
{
    return state == MS_FINISHED || state == MS_STOPPED || state == MS_ERROR;
}

static void refresh_stage_state(SystemState *state, ProcessType stage)
{
    if (is_final(state->worker_states[stage]))
        return;

    MachineState status = timeout_monitor_active(state, stage) ? MS_RUNNING : MS_IDLE;
    if (state->stage_paused[stage])
        status = MS_PAUSED;
    system_state_update_worker(state, stage, status);
}

static SupervisorAction resume_cleaning(SystemState *state)
{
    if (!state->stage_paused[CLEANING])
        return make_action(ACTION_NONE, SUPERVISOR);
    if (timeout_monitor_resume(state, CLEANING) != 0)
        return worker_failed(state, CLEANING);

    refresh_stage_state(state, CLEANING);
    return make_action(ACTION_RESUME_STAGE, CLEANING);
}

static int production_is_finished(const SystemState *state)
{
    return state->end_of_input && state->completed == state->injected;
}

static SupervisorAction finish_production(SystemState *state)
{
    state->mode = SYSTEM_FINISHED;
    state->shutting_down = 1;
    return make_action(ACTION_SHUTDOWN, SUPERVISOR);
}

static int finish_is_expected(const SystemState *state, ProcessType worker)
{
    if (!state->end_of_input || (state->mode != SYSTEM_DRAINING && state->mode != SYSTEM_FINISHED))
        return 0;

    // QC sees sensor EOF only after all stages have reported FINISHED.
    if (worker == QUALITY_CONTROL)
        return state->mode == SYSTEM_FINISHED && state->worker_states[PRESSING] == MS_FINISHED;
    if (timeout_monitor_active(state, worker))
        return 0;

    // Each stage reports FINISHED before closing its downstream batch pipe.
    for (int stage = RECEPTION; stage < (int)worker; stage++)
        if (state->worker_states[stage] != MS_FINISHED)
            return 0;

    return worker != PRESSING || production_is_finished(state);
}

SupervisorAction supervisor_decide(const SupervisorEvent *event, SystemState *state,
                                  int critical_limit, int batch_timeout)
{
    if (event == NULL || state == NULL)
        return make_action(ACTION_NONE, SUPERVISOR);

    const Message *message = &event->message;
    ProcessType worker = message->source;

    // Normal finalization still needs worker acknowledgements and safety reports.
    if (state->shutting_down &&
        !(state->mode == SYSTEM_FINISHED &&
          (message->type == MSG_WORKER_FINISHED || message->type == MSG_SENSOR_UPDATE ||
           message->type == MSG_ERROR)))
        return make_action(ACTION_NONE, SUPERVISOR);

    if (batch_timeout <= 0 || worker < RECEPTION || worker > QUALITY_CONTROL)
        return make_action(ACTION_LOG_WARNING, SUPERVISOR);

    switch (message->type) {
    case MSG_BATCH_RECEIVED:
        if (production_record_injected(state, message) != 0)
            return worker_failed(state, RECEPTION);
        timeout_monitor_progress(state);
        break;

    case MSG_STAGE_STARTED:
        if (worker > PRESSING || is_final(state->worker_states[worker]) ||
            production_batch_status(state, message->batch_id) != 0 ||
            timeout_monitor_start(state, message) != 0)
            return make_action(ACTION_LOG_WARNING, worker);

        timeout_monitor_progress(state);
        refresh_stage_state(state, worker);
        break;

    case MSG_STAGE_COMPLETED:
        if (worker > PRESSING)
            return make_action(ACTION_LOG_WARNING, worker);

        // Pressing may repeat a completion already recorded in the totals.
        if (timeout_monitor_complete(state, message) != 0 &&
            !(worker == PRESSING && production_batch_status(state, message->batch_id) == 1))
            return worker_failed(state, worker);

        if (worker == PRESSING) {
            int recorded = production_record_completed(state, message);
            if (recorded < 0)
                return worker_failed(state, PRESSING);
            if (recorded > 0)
                return make_action(ACTION_LOG_WARNING, PRESSING);
        }

        timeout_monitor_progress(state);
        refresh_stage_state(state, worker);
        if (production_is_finished(state))
            return finish_production(state);
        break;

    case MSG_SENSOR_UPDATE: {
        SensorResult result = sensor_monitor_process(state, message, critical_limit);
        if (result == SENSOR_RESULT_ERROR)
            return make_action(ACTION_LOG_WARNING, QUALITY_CONTROL);
        if (result == SENSOR_RESULT_EMERGENCY)
            return emergency_stop(state, SUPERVISOR);
        if (state->mode == SYSTEM_FINISHED)
            timeout_monitor_progress(state);
        if (result == SENSOR_RESULT_WARNING || result == SENSOR_RESULT_CRITICAL)
            return make_action(ACTION_LOG_WARNING, (ProcessType)(message->count - 1));
        break;
    }

    case MSG_ERROR:
        return worker_failed(state, worker);

    case MSG_CONVEYOR_STOPPED:
        if (worker != RECEPTION)
            return make_action(ACTION_LOG_WARNING, worker);
        if (state->end_of_input || state->stage_paused[CLEANING])
            break;
        if (timeout_monitor_pause(state, CLEANING) != 0)
            return worker_failed(state, CLEANING);
        refresh_stage_state(state, CLEANING);
        return make_action(ACTION_PAUSE_STAGE, CLEANING);

    case MSG_CONVEYOR_STARTED:
        if (worker != RECEPTION)
            return make_action(ACTION_LOG_WARNING, worker);
        if (state->end_of_input)
            break;
        return resume_cleaning(state);

    case MSG_END_OF_INPUT:
        if (production_end_input(state, message) != 0)
            return worker_failed(state, RECEPTION);
        if (production_is_finished(state))
            return finish_production(state);

        state->mode = SYSTEM_DRAINING;
        return resume_cleaning(state);

    case MSG_WORKER_FINISHED:
        if (state->worker_states[worker] == MS_FINISHED)
            break;
        if (!finish_is_expected(state, worker))
            return worker_failed(state, worker);
        system_state_update_worker(state, worker, MS_FINISHED);
        if (state->mode == SYSTEM_FINISHED)
            timeout_monitor_progress(state);
        break;

    default:
        break;
    }

    return make_action(ACTION_NONE, SUPERVISOR);
}

SupervisorAction supervisor_worker_exited(SystemState *state, ProcessType worker, int status)
{
    if (state == NULL || worker < RECEPTION || worker > QUALITY_CONTROL)
        return make_action(ACTION_LOG_WARNING, SUPERVISOR);

    // The Supervisor validates exits during normal finalization and reaps emergency stops.
    if (state->shutting_down)
        return make_action(ACTION_NONE, SUPERVISOR);

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
        state->worker_states[worker] == MS_FINISHED)
        return make_action(ACTION_NONE, SUPERVISOR);

    return worker_failed(state, worker);
}

SupervisorAction supervisor_check_timeouts(SystemState *state, int batch_timeout)
{
    if (state == NULL || state->shutting_down)
        return make_action(ACTION_NONE, SUPERVISOR);

    int overdue_batch_id;
    ProcessType overdue_stage;
    int result = timeout_monitor_check(state, batch_timeout, &overdue_batch_id, &overdue_stage);
    if (result == 1)
        return emergency_stop(state, overdue_stage);
    if (result < 0)
        return make_action(ACTION_LOG_WARNING, SUPERVISOR);

    return make_action(ACTION_NONE, SUPERVISOR);
}
