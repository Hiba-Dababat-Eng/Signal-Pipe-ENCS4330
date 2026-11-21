
#include <stdio.h>
#include <assert.h>
#include "supervisor.h"

static SupervisorAction send_event(
    SystemState *state,
    MessageType type,
    ProcessType source,
    int batch_id,
    int count
)
{
    SupervisorEvent event = {0};

    event.message.type = type;
    event.message.source = source;
    event.message.batch_id = batch_id;
    event.message.count = count;

    return supervisor_decide(&event, state, 3, 10);
}

static void test_duplicate_completion(void)
{
    SystemState state;
    assert(system_state_init(&state) == 0);

    send_event(&state, MSG_BATCH_RECEIVED, RECEPTION, 1, 0);
    send_event(&state, MSG_STAGE_STARTED, PRESSING, 1, 0);
    send_event(&state, MSG_STAGE_COMPLETED, PRESSING, 1, 0);

    assert(state.completed == 1);

    /* Duplicate completion must not increase count */
    send_event(&state, MSG_STAGE_COMPLETED, PRESSING, 1, 0);

    assert(state.completed == 1);

    printf("PASS: Duplicate completion does not increase count\n");

    system_state_destroy(&state);
}

static void test_end_of_input(void)
{
    SystemState state;
    assert(system_state_init(&state) == 0);

    send_event(&state, MSG_BATCH_RECEIVED, RECEPTION, 2, 0);

    SupervisorAction action = send_event(
        &state, MSG_END_OF_INPUT, RECEPTION, 0, 1
    );

    assert(action.type == ACTION_NONE);
    assert(state.mode == SYSTEM_DRAINING);

    send_event(&state, MSG_STAGE_STARTED, PRESSING, 2, 0);

    action = send_event(
        &state, MSG_STAGE_COMPLETED, PRESSING, 2, 0
    );

    assert(action.type == ACTION_SHUTDOWN);
    assert(state.mode == SYSTEM_FINISHED);

    printf("PASS: End of input waits for remaining batches\n");

    system_state_destroy(&state);
}

static void test_worker_failure(void)
{
    SystemState state;
    assert(system_state_init(&state) == 0);

    SupervisorAction action = send_event(
        &state, MSG_WORKER_FINISHED, WASHING, 0, 0
    );

    assert(action.type == ACTION_EMERGENCY_STOP);
    assert(state.mode == SYSTEM_EMERGENCY);

    printf("PASS: Unexpected worker finish triggers emergency\n");

    system_state_destroy(&state);
}

static void test_batch_identities(void)
{
    SystemState state;
    const int ids[] = { 42, 2, 109, 0, 7 };

    assert(system_state_init(&state) == 0);
    for (int i = 0; i < 5; i++)
        assert(send_event(&state, MSG_BATCH_RECEIVED, RECEPTION, ids[i], 0).type == ACTION_NONE);
    for (int i = 4; i >= 0; i--) {
        send_event(&state, MSG_STAGE_STARTED, PRESSING, ids[i], 0);
        assert(send_event(&state, MSG_STAGE_COMPLETED, PRESSING, ids[i], 0).type == ACTION_NONE);
    }
    assert(state.injected == 5 && state.completed == 5);
    assert(send_event(&state, MSG_END_OF_INPUT, RECEPTION, 0, 5).type == ACTION_SHUTDOWN);
    system_state_destroy(&state);

    assert(system_state_init(&state) == 0);
    send_event(&state, MSG_BATCH_RECEIVED, RECEPTION, 42, 0);
    assert(send_event(&state, MSG_BATCH_RECEIVED, RECEPTION, 42, 0).type == ACTION_EMERGENCY_STOP);
    assert(state.injected == 1);
    system_state_destroy(&state);

    assert(system_state_init(&state) == 0);
    send_event(&state, MSG_BATCH_RECEIVED, RECEPTION, 42, 0);
    assert(send_event(&state, MSG_STAGE_COMPLETED, PRESSING, 99, 0).type == ACTION_EMERGENCY_STOP);
    assert(state.completed == 0);
    system_state_destroy(&state);
}

int main(void)
{
    test_batch_identities();
    test_duplicate_completion();
    test_end_of_input();
    test_worker_failure();

    printf("\nALL FINAL TESTS PASSED!\n");

    return 0;
}
