
#include <stdio.h>
#include <assert.h>
#include <time.h>

#include "supervisor.h"

static void test_sensor_emergency(void)
{
    SystemState state;
    assert(system_state_init(&state) == 0);

    SupervisorEvent event = {0};

    event.message.type = MSG_SENSOR_UPDATE;
    event.message.source = QUALITY_CONTROL;
    event.message.section = WASHING;
    event.message.level = LEVEL_CRITICAL;

    SupervisorAction action;

    action = supervisor_decide(&event, &state, 3, 10);
    assert(action.type == ACTION_LOG_WARNING);

    action = supervisor_decide(&event, &state, 3, 10);
    assert(action.type == ACTION_LOG_WARNING);

    action = supervisor_decide(&event, &state, 3, 10);
    assert(action.type == ACTION_EMERGENCY_STOP);
    assert(state.mode == SYSTEM_EMERGENCY);

    printf("PASS: Sensor critical emergency\n");

    system_state_destroy(&state);
}

static void test_batch_timeout(void)
{
    SystemState state;
    assert(system_state_init(&state) == 0);

    SupervisorEvent event = {0};

    event.message.type = MSG_STAGE_STARTED;
    event.message.source = CRUSHING;
    event.message.batch_id = 5;

    SupervisorAction action =
        supervisor_decide(&event, &state, 3, 10);

    assert(action.type == ACTION_NONE);
    assert(state.timer_count == 1);

    /*
     * Simulate a stage that started
     * more than 10 seconds ago.
     */
    state.timers[0].started_at.tv_sec -= 11;

    action = supervisor_check_timeouts(&state, 10);

    assert(action.type == ACTION_EMERGENCY_STOP);
    assert(action.target == CRUSHING);
    assert(state.mode == SYSTEM_EMERGENCY);

    printf("PASS: Batch timeout emergency\n");

    system_state_destroy(&state);
}

static void test_conveyor_control(void)
{
    SystemState state;
    assert(system_state_init(&state) == 0);

    SupervisorEvent event = {0};

    event.message.type = MSG_CONVEYOR_STOPPED;
    event.message.source = RECEPTION;

    SupervisorAction action =
        supervisor_decide(&event, &state, 3, 10);

    assert(action.type == ACTION_PAUSE_STAGE);
    assert(action.target == CLEANING);
    assert(state.worker_states[CLEANING] == MS_PAUSED);

    event.message.type = MSG_CONVEYOR_STARTED;

    action = supervisor_decide(&event, &state, 3, 10);

    assert(action.type == ACTION_RESUME_STAGE);
    assert(action.target == CLEANING);
    assert(state.worker_states[CLEANING] == MS_RUNNING);

    printf("PASS: Conveyor pause and resume\n");

    system_state_destroy(&state);
}

int main(void)
{
    test_sensor_emergency();
    test_batch_timeout();
    test_conveyor_control();

    printf("\nALL EMERGENCY TESTS PASSED!\n");

    return 0;
}
