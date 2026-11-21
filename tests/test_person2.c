
#include <stdio.h>
#include <assert.h>
#include <string.h>

#include "supervisor.h"

int main(void)
{
    SystemState state;

    /* Test 1: Initialize system */
    assert(system_state_init(&state) == 0);
    assert(state.mode == SYSTEM_INIT);
    assert(state.injected == 0);
    assert(state.completed == 0);

    printf("PASS: System initialization\n");

    /* Test 2: Receive a batch */
    SupervisorEvent event = {0};

    event.message.type = MSG_BATCH_RECEIVED;
    event.message.source = RECEPTION;
    event.message.batch_id = 1;

    SupervisorAction action =
        supervisor_decide(&event, &state, 3, 10);

    assert(action.type == ACTION_NONE);
    assert(state.injected == 1);

    printf("PASS: Batch received\n");

    /* Test 3: Start Pressing */
    memset(&event, 0, sizeof(event));

    event.message.type = MSG_STAGE_STARTED;
    event.message.source = PRESSING;
    event.message.batch_id = 1;

    action = supervisor_decide(&event, &state, 3, 10);

    assert(action.type == ACTION_NONE);
    assert(state.timer_count == 1);
    assert(state.timers[0].active == 1);

    printf("PASS: Stage timer started\n");

    /* Test 4: Complete Pressing */
    event.message.type = MSG_STAGE_COMPLETED;

    action = supervisor_decide(&event, &state, 3, 10);

    assert(action.type == ACTION_NONE);
    assert(state.completed == 1);
    assert(state.timer_count == 0);

    printf("PASS: Batch completed\n");

    /* Test 5: End of input */
    memset(&event, 0, sizeof(event));

    event.message.type = MSG_END_OF_INPUT;
    event.message.source = RECEPTION;
    event.message.count = 1;

    action = supervisor_decide(&event, &state, 3, 10);

    assert(action.type == ACTION_SHUTDOWN);
    assert(state.mode == SYSTEM_FINISHED);

    printf("PASS: Normal shutdown\n");

    system_state_destroy(&state);

    printf("\nALL TESTS PASSED!\n");

    return 0;
}
