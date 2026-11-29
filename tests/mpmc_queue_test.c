/* Host stress test for the exact bounded MPMC queue used by SMP boot tests. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "mpmc_queue.h"

#define PRODUCERS 4u
#define CONSUMERS 4u
#define ITEMS_PER_PRODUCER 50000u
#define TOTAL_ITEMS (PRODUCERS * ITEMS_PER_PRODUCER)

static struct o0_mpmc_queue queue;
static volatile uint64_t producers_done;
static volatile uint64_t consumed;
static volatile uint32_t seen[TOTAL_ITEMS];

static void *producer(void *arg) {
    uint64_t id = (uint64_t)(uintptr_t)arg;
    for (uint64_t i = 0; i < ITEMS_PER_PRODUCER; ++i) {
        uint64_t value = id * ITEMS_PER_PRODUCER + i;
        while (!o0_mpmc_try_push(&queue, value)) {
            __asm__ volatile("pause" ::: "memory");
        }
    }
    __atomic_add_fetch(&producers_done, 1u, __ATOMIC_RELEASE);
    return NULL;
}

static void *consumer(void *arg) {
    (void)arg;
    while (__atomic_load_n(&consumed, __ATOMIC_ACQUIRE) < TOTAL_ITEMS) {
        uint64_t value;
        if (o0_mpmc_try_pop(&queue, &value)) {
            if (value >= TOTAL_ITEMS) {
                fprintf(stderr, "out-of-range value: %llu\n",
                        (unsigned long long)value);
                abort();
            }
            __atomic_add_fetch(&seen[value], 1u, __ATOMIC_RELAXED);
            __atomic_add_fetch(&consumed, 1u, __ATOMIC_RELEASE);
        } else if (__atomic_load_n(&producers_done, __ATOMIC_ACQUIRE) == PRODUCERS &&
                   __atomic_load_n(&consumed, __ATOMIC_ACQUIRE) == TOTAL_ITEMS) {
            break;
        } else {
            __asm__ volatile("pause" ::: "memory");
        }
    }
    return NULL;
}

int main(void) {
    pthread_t producers[PRODUCERS], consumers[CONSUMERS];
    o0_mpmc_init(&queue);
    producers_done = 0;
    consumed = 0;

    for (uintptr_t i = 0; i < CONSUMERS; ++i) {
        if (pthread_create(&consumers[i], NULL, consumer, NULL) != 0) return 2;
    }
    for (uintptr_t i = 0; i < PRODUCERS; ++i) {
        if (pthread_create(&producers[i], NULL, producer, (void *)i) != 0) return 2;
    }
    for (uint32_t i = 0; i < PRODUCERS; ++i) pthread_join(producers[i], NULL);
    for (uint32_t i = 0; i < CONSUMERS; ++i) pthread_join(consumers[i], NULL);

    if (consumed != TOTAL_ITEMS) {
        fprintf(stderr, "lost items: consumed=%llu expected=%u\n",
                (unsigned long long)consumed, TOTAL_ITEMS);
        return 1;
    }
    for (uint32_t i = 0; i < TOTAL_ITEMS; ++i) {
        if (__atomic_load_n(&seen[i], __ATOMIC_RELAXED) != 1u) {
            fprintf(stderr, "item %u observed %u times\n", i,
                    __atomic_load_n(&seen[i], __ATOMIC_RELAXED));
            return 1;
        }
    }
    printf("MPMC queue: PASS (%u items, %u producers, %u consumers)\n",
           TOTAL_ITEMS, PRODUCERS, CONSUMERS);
    return 0;
}
