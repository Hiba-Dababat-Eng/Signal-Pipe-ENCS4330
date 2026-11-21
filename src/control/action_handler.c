
#include "supervisor.h"

#include <sys/wait.h>

/* Create a SupervisorAction */
static SupervisorAction make_action(
    SupervisorActionType type,
    ProcessType target
)
{
    SupervisorAction action;

    action.type = type;
    action.target = target;

    return action;
}

/* Check whether all production batches are completed */
static int production_is_finished(const SystemState *state)
{
    return state->end_of_input &&
           state->completed == state->injected;
}

/*
 * Check whether a worker may finish now as part of normal draining.
 * EOF travels Reception -> Cleaning -> ... -> Pressing, so a production
 * stage may finish only after end of input and after every upstream
 * stage has finished. Pressing must also have completed every batch.
 * Quality Control only finishes on shutdown, never during draining.
 */
static int finish_is_expected(const SystemState *state, ProcessType worker)
{
    if (state->mode != SYSTEM_DRAINING || !state->end_of_input) {
        return 0;
    }

    if (worker < RECEPTION || worker > PRESSING) {
        return 0;
    }

    for (int i = RECEPTION; i < (int)worker; i++) {
        if (state->worker_states[i] != MS_FINISHED) {
            return 0;
        }
    }

    if (worker == PRESSING && state->completed != state->injected) {
        return 0;
    }

    return 1;
}

/*
 * Main Supervisor decision function.
 * Receives an event, updates system state,
 * and returns the required action.
 */
SupervisorAction supervisor_decide(
    const SupervisorEvent *event,
    SystemState *state,
    int critical_limit,
    int batch_timeout
)
{
    if (event == NULL || state == NULL) {
        return make_action(ACTION_NONE, SUPERVISOR);
    }

    if (state->shutting_down) {
        return make_action(ACTION_NONE, SUPERVISOR);
    }

    /* Validate timeout configuration */
    if (batch_timeout <= 0) {
        return make_action(ACTION_LOG_WARNING, SUPERVISOR);
    }

    /* The Supervisor checks timeouts after consuming the queued report prefix. */
    const Message *message = &event->message;

    switch (message->type) {

        /* New batch received by Reception */
        case MSG_BATCH_RECEIVED:

            if (production_record_injected(state, message) != 0) {
                state->mode = SYSTEM_EMERGENCY;
                state->shutting_down = 1;
                return make_action(ACTION_EMERGENCY_STOP, RECEPTION);
            }

            return make_action(ACTION_NONE, SUPERVISOR);


        /* A production stage starts processing */
        case MSG_STAGE_STARTED:

            if (timeout_monitor_start(state, message) != 0) {
                return make_action(
                    ACTION_LOG_WARNING,
                    message->source
                );
            }

            system_state_update_worker(
                state,
                message->source,
                MS_RUNNING
            );

            return make_action(ACTION_NONE, SUPERVISOR);


        /* A production stage completes processing */
        case MSG_STAGE_COMPLETED:
            if (message->source == PRESSING &&
                !production_batch_admitted(state, message->batch_id)) {
                state->mode = SYSTEM_EMERGENCY;
                state->shutting_down = 1;
                return make_action(ACTION_EMERGENCY_STOP, PRESSING);
            }

            if (timeout_monitor_complete(state, message) != 0) {
                return make_action(
                    ACTION_LOG_WARNING,
                    message->source
                );
            }

            /* Only Pressing completion counts */
            if (message->source == PRESSING) {

                int result = production_record_completed(
                    state,
                    message
                );

                if (result < 0) {
                    return make_action(
                        ACTION_LOG_WARNING,
                        PRESSING
                    );
                }
            }

            if (production_is_finished(state)) {

                state->mode = SYSTEM_FINISHED;
                state->shutting_down = 1;

                return make_action(
                    ACTION_SHUTDOWN,
                    SUPERVISOR
                );
            }

            return make_action(ACTION_NONE, SUPERVISOR);


        /* Sensor updates from Quality Control */
        case MSG_SENSOR_UPDATE: {

            SensorResult result = sensor_monitor_process(
                state,
                message,
                critical_limit
            );

            if (result == SENSOR_RESULT_ERROR) {
                return make_action(
                    ACTION_LOG_WARNING,
                    QUALITY_CONTROL
                );
            }

            if (result == SENSOR_RESULT_WARNING ||
                result == SENSOR_RESULT_CRITICAL) {

                return make_action(
                    ACTION_LOG_WARNING,
                    message->section
                );
            }

            if (result == SENSOR_RESULT_EMERGENCY) {

                state->mode = SYSTEM_EMERGENCY;
                state->shutting_down = 1;

                return make_action(
                    ACTION_EMERGENCY_STOP,
                    SUPERVISOR
                );
            }

            return make_action(ACTION_NONE, SUPERVISOR);
        }


        /* Explicit warning */
        case MSG_WARNING:

            return make_action(
                ACTION_LOG_WARNING,
                message->source
            );


        /* Explicit error */
        case MSG_ERROR:

            return make_action(
                ACTION_LOG_WARNING,
                message->source
            );


        /* Conveyor stopped: pause Cleaning */
        case MSG_CONVEYOR_STOPPED:
            if (state->end_of_input)
                return make_action(ACTION_NONE, SUPERVISOR);

            system_state_update_worker(
                state,
                CLEANING,
                MS_PAUSED
            );

            timeout_monitor_pause(state, CLEANING);

            return make_action(
                ACTION_PAUSE_STAGE,
                CLEANING
            );


        /* Conveyor started: resume Cleaning */
        case MSG_CONVEYOR_STARTED:

            system_state_update_worker(
                state,
                CLEANING,
                MS_RUNNING
            );

            timeout_monitor_resume(state, CLEANING);

            return make_action(
                ACTION_RESUME_STAGE,
                CLEANING
            );


        /* Reception finished injecting batches */
        case MSG_END_OF_INPUT: {

            int result = production_end_input(
                state,
                message
            );

            if (result != 0) {
                state->mode = SYSTEM_EMERGENCY;
                state->shutting_down = 1;
                return make_action(ACTION_EMERGENCY_STOP, RECEPTION);
            }

            /* All batches already completed */
            if (production_is_finished(state)) {

                state->mode = SYSTEM_FINISHED;
                state->shutting_down = 1;

                return make_action(
                    ACTION_SHUTDOWN,
                    SUPERVISOR
                );
            }

            /* Wait for remaining batches */
            state->mode = SYSTEM_DRAINING;

            /* Resume Cleaning if paused */
            if (state->stage_paused[CLEANING]) {

                system_state_update_worker(
                    state,
                    CLEANING,
                    MS_RUNNING
                );

                timeout_monitor_resume(state, CLEANING);

                return make_action(
                    ACTION_RESUME_STAGE,
                    CLEANING
                );
            }

            return make_action(ACTION_NONE, SUPERVISOR);
        }


        /* Worker finished */
        case MSG_WORKER_FINISHED:

            if (message->source < RECEPTION ||
                message->source > QUALITY_CONTROL) {

                return make_action(
                    ACTION_LOG_WARNING,
                    SUPERVISOR
                );
            }

            system_state_update_worker(
                state,
                message->source,
                MS_FINISHED
            );

            /* Normal draining: this stage's input reached EOF */
            if (finish_is_expected(state, message->source)) {
                return make_action(ACTION_NONE, SUPERVISOR);
            }

            /*
             * Unexpected worker termination
             * is treated as an emergency.
             */
            if (!state->shutting_down) {

                state->mode = SYSTEM_EMERGENCY;
                state->shutting_down = 1;

                return make_action(
                    ACTION_EMERGENCY_STOP,
                    SUPERVISOR
                );
            }

            return make_action(ACTION_NONE, SUPERVISOR);


        default:

            return make_action(ACTION_NONE, SUPERVISOR);
    }
}

/*
 * Decide about a worker process that has exited.
 * status is the raw waitpid() status from Member 1.
 */
SupervisorAction supervisor_worker_exited(
    SystemState *state,
    ProcessType worker,
    int status
)
{
    if (state == NULL ||
        worker < RECEPTION ||
        worker > QUALITY_CONTROL) {
        return make_action(ACTION_LOG_WARNING, SUPERVISOR);
    }

    /* Exits during shutdown or emergency were requested by us */
    if (state->shutting_down) {
        return make_action(ACTION_NONE, SUPERVISOR);
    }

    /*
     * Normal completion: the worker reported MSG_WORKER_FINISHED
     * (already checked against the pipeline order by
     * supervisor_decide) and exited with code 0.
     * Exit code 0 alone is not enough.
     */
    if (WIFEXITED(status) &&
        WEXITSTATUS(status) == 0 &&
        state->worker_states[worker] == MS_FINISHED) {
        return make_action(ACTION_NONE, SUPERVISOR);
    }

    /* Crash, nonzero exit, or exit without a finish report */
    system_state_update_worker(state, worker, MS_ERROR);

    state->mode = SYSTEM_EMERGENCY;
    state->shutting_down = 1;

    return make_action(ACTION_EMERGENCY_STOP, worker);
}

/*
 * Periodically check processing timers.
 * Called by the Supervisor event loop.
 */
SupervisorAction supervisor_check_timeouts(
    SystemState *state,
    int batch_timeout
)
{
    if (state == NULL || state->shutting_down) {
        return make_action(ACTION_NONE, SUPERVISOR);
    }

    int overdue_batch_id = -1;
    ProcessType overdue_stage = SUPERVISOR;

    int result = timeout_monitor_check(
        state,
        batch_timeout,
        &overdue_batch_id,
        &overdue_stage
    );

    if (result == 1) {

        state->mode = SYSTEM_EMERGENCY;
        state->shutting_down = 1;

        return make_action(
            ACTION_EMERGENCY_STOP,
            overdue_stage
        );
    }

    if (result < 0) {
        return make_action(
            ACTION_LOG_WARNING,
            SUPERVISOR
        );
    }

    return make_action(ACTION_NONE, SUPERVISOR);
}
