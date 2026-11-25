#include "supervisor.h"
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

//Track how many olive batches enter and finish production, prevent duplicate counting, and calculate the total oil and byproducts produced.


//Searches for a batch using its ID
static int find_batch(const SystemState *state, int id)
{
    for (int i = 0; i < state->injected; i++)
        if (state->batch_tracking.admitted[i].id == id)
            return i;
    return -1;
}

int production_batch_status(const SystemState *state, int batch_id)
{
    int index = state != NULL ? find_batch(state, batch_id) : -1;
    return index < 0 ? -1 : state->batch_tracking.admitted[index].completed;
}

int production_batch_admitted(const SystemState *state, int batch_id)
{
    return production_batch_status(state, batch_id) >= 0;
}

/* Admission IDs must be unique, regardless of their order or value. */
int production_record_injected(SystemState *state, const Message *message)
{
    if (state == NULL || message == NULL || message->type != MSG_BATCH_RECEIVED ||
        message->source != RECEPTION || message->batch_id < 0 || state->end_of_input ||
        production_batch_admitted(state, message->batch_id))
        return -1;

    BatchTracking *tracking = &state->batch_tracking;
    if (state->injected == tracking->capacity) {
        if (tracking->capacity > INT_MAX / 2)
            return -1;
        int capacity = tracking->capacity ? tracking->capacity * 2 : 8;
        if ((size_t) capacity > SIZE_MAX / sizeof(*tracking->admitted))
            return -1;
        void *admitted = realloc(tracking->admitted, (size_t) capacity * sizeof(*tracking->admitted));
        if (admitted == NULL)
            return -1;
        tracking->admitted = admitted;
        tracking->capacity = capacity;
    }

    tracking->admitted[state->injected].id = message->batch_id;
    tracking->admitted[state->injected].completed = 0;
    state->injected++;
    return 0;
}

int production_record_completed(SystemState *state, const Message *message)
{
    if (state == NULL || message == NULL || message->type != MSG_STAGE_COMPLETED ||
        message->source != PRESSING)
        return -1;

    int index = find_batch(state, message->batch_id);
    if (index == -1)
        return -1;
    /* Pressing's outputs must be real masses, or the totals would be wrong */
    if (!isfinite(message->oil) || !isfinite(message->vegetable_water) ||
        !isfinite(message->pomace) || message->oil < 0 ||
        message->vegetable_water < 0 || message->pomace < 0)
        return -1;
    if (state->batch_tracking.admitted[index].completed)
        return 1;

    state->batch_tracking.admitted[index].completed = 1;
    state->completed++;
    state->oil_produced += message->oil;
    state->vegetable_water_produced += message->vegetable_water;
    state->pomace_produced += message->pomace;
    return 0;
}

//Called when reception sends MSG_END_OF_INPUT
int production_end_input(
    SystemState *state,
    const Message *message
)
{
    if (state == NULL || message == NULL) {
        return -1;
    }

    if (message->type != MSG_END_OF_INPUT ||
        message->source != RECEPTION ||
        message->count < 0) {
        return -1;
    }

    /* Check expected batch count */
    if (message->count != state->injected) {
        return 1;
    }

    state->end_of_input = 1;
    return 0;
}
