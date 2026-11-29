/* Bounded MPMC queue (Vyukov sequence-number algorithm).
 *
 * Capacity must be a power of two. Producers/consumers may retry on full/empty.
 * Each slot's sequence is the publication/reuse barrier; queue positions are
 * claimed with relaxed CAS and payload visibility is acquire/release.
 */
#ifndef O0_MPMC_QUEUE_H
#define O0_MPMC_QUEUE_H

#include <stdbool.h>
#include <stdint.h>

#define O0_MPMC_CAPACITY 64u
#define O0_MPMC_MASK (O0_MPMC_CAPACITY - 1u)

struct o0_mpmc_slot {
    volatile uint64_t sequence;
    uint64_t value;
};

struct o0_mpmc_queue {
    volatile uint64_t enqueue_pos;
    volatile uint64_t dequeue_pos;
    struct o0_mpmc_slot slots[O0_MPMC_CAPACITY];
};

static inline void o0_mpmc_init(struct o0_mpmc_queue *q) {
    q->enqueue_pos = 0;
    q->dequeue_pos = 0;
    for (uint64_t i = 0; i < O0_MPMC_CAPACITY; ++i) {
        q->slots[i].sequence = i;
        q->slots[i].value = 0;
    }
}

/* Returns false when the bounded queue is full. */
static inline bool o0_mpmc_try_push(struct o0_mpmc_queue *q, uint64_t value) {
    uint64_t pos = __atomic_load_n(&q->enqueue_pos, __ATOMIC_RELAXED);
    for (;;) {
        struct o0_mpmc_slot *slot = &q->slots[pos & O0_MPMC_MASK];
        uint64_t seq = __atomic_load_n(&slot->sequence, __ATOMIC_ACQUIRE);
        int64_t difference = (int64_t)seq - (int64_t)pos;
        if (difference == 0) {
            uint64_t next = pos + 1u;
            if (__atomic_compare_exchange_n(&q->enqueue_pos, &pos, next, true,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                slot->value = value;
                __atomic_store_n(&slot->sequence, next, __ATOMIC_RELEASE);
                return true;
            }
        } else if (difference < 0) {
            return false;
        } else {
            pos = __atomic_load_n(&q->enqueue_pos, __ATOMIC_RELAXED);
        }
    }
}

/* Returns false when the bounded queue is empty. */
static inline bool o0_mpmc_try_pop(struct o0_mpmc_queue *q, uint64_t *value) {
    if (value == NULL) return false;
    uint64_t pos = __atomic_load_n(&q->dequeue_pos, __ATOMIC_RELAXED);
    for (;;) {
        struct o0_mpmc_slot *slot = &q->slots[pos & O0_MPMC_MASK];
        uint64_t seq = __atomic_load_n(&slot->sequence, __ATOMIC_ACQUIRE);
        uint64_t expected = pos + 1u;
        int64_t difference = (int64_t)seq - (int64_t)expected;
        if (difference == 0) {
            uint64_t next = pos + 1u;
            if (__atomic_compare_exchange_n(&q->dequeue_pos, &pos, next, true,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                *value = slot->value;
                __atomic_store_n(&slot->sequence,
                                 pos + O0_MPMC_CAPACITY, __ATOMIC_RELEASE);
                return true;
            }
        } else if (difference < 0) {
            return false;
        } else {
            pos = __atomic_load_n(&q->dequeue_pos, __ATOMIC_RELAXED);
        }
    }
}

#endif
