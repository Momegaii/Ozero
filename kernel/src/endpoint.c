/* Ozero kernel - IPC endpoints. See ADR 0008 section 6. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ozero/budget.h"
#include "ozero/endpoint.h"
#include "ozero/object.h"
#include "ozero/irq.h"
#include "ozero/status.h"
#include "ozero/types.h"

#include "thread_internal.h"

static void endpoint_fail_waiters(struct o0_endpoint *endpoint, bool closed) {
    struct o0_thread *receivers[O0_IPC_MAX_RECEIVERS];
    struct o0_thread *senders[O0_IPC_QUEUE_DEPTH];
    struct o0_object *release[O0_IPC_QUEUE_DEPTH * O0_IPC_MAX_HANDLES];
    uint32_t receiver_count = 0;
    uint32_t sender_count = 0;
    uint32_t release_count = 0;

    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&endpoint->lock);
    if (closed) {
        endpoint->closed = true;
    } else {
        endpoint->peer_dead = true;
    }
    for (uint32_t i = 0; i < endpoint->receiver_count; ++i) {
        if (endpoint->receivers[i] != NULL) {
            receivers[receiver_count++] = endpoint->receivers[i];
        }
        endpoint->receivers[i] = NULL;
    }
    endpoint->receiver_count = 0;

    for (uint32_t i = 0; i < O0_IPC_QUEUE_DEPTH; ++i) {
        struct o0_ipc_message *message = &endpoint->messages[i];
        if (message->sender != NULL) {
            senders[sender_count++] = message->sender;
        }
        for (uint32_t j = 0; j < message->xfer_count; ++j) {
            if (message->xfers[j].object != NULL) {
                release[release_count++] = message->xfers[j].object;
            }
            message->xfers[j].object = NULL;
            message->xfers[j].rights = 0;
        }
        message->xfer_count = 0;
        message->len = 0;
        message->sender = NULL;
    }
    endpoint->head = 0;
    endpoint->tail = 0;
    endpoint->count = 0;
    o0_spin_unlock(&endpoint->lock);
    o0_irq_restore(irq);

    /* Drop object references and wake peers only after releasing the endpoint
     * lock; destructors and scheduler paths take their own locks. */
    for (uint32_t i = 0; i < release_count; ++i) {
        o0_object_unref(release[i]);
    }
    for (uint32_t i = 0; i < receiver_count; ++i) {
        o0_thread_wake_result(receivers[i], O0_EPEER);
    }
    for (uint32_t i = 0; i < sender_count; ++i) {
        o0_thread_wake_result(senders[i], O0_EPEER);
    }
}

static void endpoint_destroy(struct o0_object *object) {
    endpoint_fail_waiters((struct o0_endpoint *)object, true);
}

O0_NODISCARD o0_status o0_endpoint_create(struct o0_budget *budget, bool reply_only,
                                          struct o0_endpoint **out) {
    if (budget == NULL || out == NULL) {
        return O0_EINVAL;
    }
    struct o0_object *object = NULL;
    o0_status st = o0_object_alloc(O0_OBJ_ENDPOINT, sizeof(struct o0_endpoint),
                                   budget, endpoint_destroy, &object);
    if (st != O0_OK) {
        return st;
    }
    struct o0_endpoint *endpoint = (struct o0_endpoint *)object;
    for (uint32_t i = 0; i < O0_IPC_QUEUE_DEPTH; ++i) {
        endpoint->messages[i].len = 0;
        endpoint->messages[i].xfer_count = 0;
        endpoint->messages[i].sender = NULL;
        endpoint->messages[i].reserved = 0;
        for (uint32_t j = 0; j < O0_IPC_MAX_HANDLES; ++j) {
            endpoint->messages[i].xfers[j].object = NULL;
            endpoint->messages[i].xfers[j].rights = 0;
            endpoint->messages[i].xfers[j].reserved = 0;
        }
    }
    for (uint32_t i = 0; i < O0_IPC_MAX_RECEIVERS; ++i) {
        endpoint->receivers[i] = NULL;
    }
    endpoint->head = 0;
    endpoint->tail = 0;
    endpoint->count = 0;
    endpoint->receiver_count = 0;
    endpoint->closed = false;
    endpoint->peer_dead = false;
    endpoint->reply_only = reply_only;
    endpoint->reserved = 0;
    o0_spin_init_ordered(&endpoint->lock, O0_LOCK_ORDER_DEFAULT);
    *out = endpoint;
    return O0_OK;
}

void o0_endpoint_holder_gone(struct o0_endpoint *endpoint) {
    if (endpoint == NULL) {
        return;
    }
    endpoint_fail_waiters(endpoint, false);
}
