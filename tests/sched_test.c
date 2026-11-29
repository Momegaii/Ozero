/* Ozero kernel - scheduler unit test (host build).
 *
 * kernel/src/sched.c is included with the architecture pieces stubbed out, so
 * the selection, accounting and preemption rules run on the host without any
 * real context switching.
 *
 * Run it with `make test`.
 */

#include <stdbool.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ozero/cpu.h"
#include "ozero/cpu_local.h"
#include "ozero/irq.h"
#include "ozero/status.h"
#include "ozero/sync.h"
#include "ozero/thread.h"
#include "ozero/types.h"

#include "../kernel/src/thread_internal.h"

/* ---- stubs ---- */

struct o0_as {
    int unused;
};

static struct o0_as kernel_as_stub;

o0_as_t *o0_as_kernel(void) {
    return &kernel_as_stub;
}

o0_as_t *o0_as_active(void) {
    return &kernel_as_stub;
}

o0_status o0_as_activate(o0_as_t *as) {
    (void)as;
    return O0_OK;
}

void o0_arch_set_rsp0(uint64_t rsp0) {
    (void)rsp0;
}

struct o0_cpu_local o0_cpu_local[O0_MAX_CPUS];

static uint32_t ipi_calls;
static o0_status ipi_result;
static _Thread_local uint32_t active_cpu;
static uint32_t online_cpu_count;
uint32_t o0_cpu_index(void) { return active_cpu; }
uint32_t o0_cpu_count(void) { return O0_MAX_CPUS; }
o0_status o0_lapic_send_ipi(uint32_t apic_id, uint32_t vector) {
    (void)apic_id;
    (void)vector;
    __atomic_add_fetch(&ipi_calls, 1u, __ATOMIC_RELAXED);
    return ipi_result;
}
struct o0_cpu_local *o0_cpu_local_current(void) { return &o0_cpu_local[active_cpu]; }
uint32_t o0_cpu_local_online_count(void) { return online_cpu_count; }

void o0_cpu_relax(void) {
    __asm__ volatile("pause" ::: "memory");
}

void o0_serial_puts(const char *text) { (void)text; }
void o0_serial_dec(uint64_t value) { (void)value; }
void o0_serial_hex(uint64_t value) { (void)value; }

static uint32_t switches;
static uint32_t idle_calls;
static uint32_t thread_tick_calls;

void x86_64_context_switch(uint64_t *save_rsp, uint64_t new_rsp) {
    /* Pretend the switch happened: record it so the test can assert on it. */
    (void)save_rsp;
    (void)new_rsp;
    ++switches;
}

void o0_thread_tick(uint64_t now) {
    (void)now;
    ++thread_tick_calls;
}

void o0_thread_reap_detached(void) {}

o0_status o0_thread_migrate(o0_thread_t *thread, uint32_t cpu) {
    return o0_sched_migrate(thread, cpu);
}

void o0_cpu_idle(void) {
    ++idle_calls;
}

o0_irq_state_t o0_irq_save(void) { return 0; }
void o0_irq_restore(o0_irq_state_t state) { (void)state; }

/* Threads are represented by plain structures here; only the pieces the
 * scheduler touches are implemented. */
const char *o0_thread_name(const o0_thread_t *thread) {
    return thread != NULL ? thread->name : "";
}

void o0_thread_wake(struct o0_thread *thread) {
    if (thread == NULL || thread->state != O0_THREAD_BLOCKED) {
        return;
    }
    thread->state = O0_THREAD_READY;
    thread->block_reason = O0_BLOCK_NONE;
    o0_sched_enqueue(thread);
}

#include "../kernel/src/sched.c"

static int failures;
static int tests_run;

#define TEST(name)                                            \
    do {                                                      \
        ++tests_run;                                          \
        printf("  TEST: %s ... ", name);                      \
        fflush(stdout);                                       \
    } while (0)

#define PASS()                                                \
    do {                                                      \
        printf("PASS\n");                                     \
    } while (0)

#define FAIL(msg)                                             \
    do {                                                      \
        printf("FAIL: %s\n", msg);                            \
        ++failures;                                           \
    } while (0)

#define ASSERT(cond, msg)                                     \
    do {                                                      \
        if (!(cond)) {                                        \
            FAIL(msg);                                        \
            return;                                           \
        }                                                     \
    } while (0)

static struct o0_thread pool[8];
static uint32_t pool_used;

static struct o0_thread *make_thread(const char *name, int32_t priority) {
    struct o0_thread *thread = &pool[pool_used++];
    memset(thread, 0, sizeof(*thread));
    snprintf(thread->name, sizeof(thread->name), "%s", name);
    thread->priority = priority;
    thread->state = O0_THREAD_READY;
    thread->timeslice = 5;
    thread->preemptible = true;
    thread->rsp = 0x1000;
    return thread;
}

static void reset_scheduler(void) {
    pool_used = 0;
    active_cpu = 0;
    online_cpu_count = O0_MAX_CPUS;
    ipi_calls = 0;
    ipi_result = O0_OK;
    switches = 0;
    idle_calls = 0;
    thread_tick_calls = 0;
    for (uint32_t i = 0; i < O0_MAX_CPUS; ++i) {
        o0_cpu_local[i].online = 1;
        o0_cpu_local[i].cpu_index = i;
        o0_cpu_local[i].apic_id = i;
        o0_cpu_local[i].resched_pending = 0;
        o0_cpu_local[i].lock_depth = 0;
        memset(o0_cpu_local[i].held_locks, 0, sizeof(o0_cpu_local[i].held_locks));
        o0_cpu_local[i].current = 0;
    }
    o0_sched_init();
    o0_sched_set_hz(100);
    o0_sched_set_preemption(false);
}

static bool runqueue_valid(uint32_t cpu) {
    if (cpu >= O0_MAX_CPUS) return false;
    struct o0_runqueue *rq = &runqueues[cpu];
    uint32_t count = 0;
    struct o0_thread *last = NULL;
    for (struct o0_thread *t = rq->head; t != NULL; t = t->next_ready) {
        if (++count > O0_MAX_THREADS + O0_MAX_CPUS + 4u) return false;
        if (!t->on_runqueue || t->cpu != cpu || t->state != O0_THREAD_READY) {
            return false;
        }
        last = t;
    }
    return count == rq->count && last == rq->tail &&
           ((rq->head == NULL) == (rq->tail == NULL));
}

static uint32_t thread_queue_occurrences(const struct o0_thread *thread) {
    uint32_t found = 0;
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        for (struct o0_thread *t = runqueues[cpu].head; t != NULL;
             t = t->next_ready) {
            if (t == thread) ++found;
        }
    }
    return found;
}

static void test_priority_selection(void) {
    TEST("priority selection");
    reset_scheduler();

    struct o0_thread *low = make_thread("low", 0);
    struct o0_thread *high = make_thread("high", 10);
    struct o0_thread *mid = make_thread("mid", 5);

    o0_sched_enqueue(low);
    o0_sched_enqueue(low); /* duplicate publication must be ignored */
    o0_sched_enqueue(high);
    o0_sched_enqueue(mid);
    ASSERT(o0_sched_ready_count() == 3, "ready count should be 3");

    o0_sched_yield();
    ASSERT(strcmp(o0_thread_name(o0_sched_current()), "high") == 0,
           "highest priority thread should run first");
    ASSERT(switches == 1, "exactly one context switch expected");
    /* The idle thread is queued back, so low, mid and idle remain. */
    ASSERT(o0_sched_ready_count() == 3, "preempted idle thread should be queued");

    o0_sched_yield();
    ASSERT(strcmp(o0_thread_name(o0_sched_current()), "mid") == 0,
           "next highest priority should run second");
    PASS();
}

static void test_fifo_within_priority(void) {
    TEST("FIFO within one priority");
    reset_scheduler();

    struct o0_thread *first = make_thread("first", 0);
    struct o0_thread *second = make_thread("second", 0);
    o0_sched_enqueue(first);
    o0_sched_enqueue(second);

    o0_sched_yield();
    ASSERT(strcmp(o0_thread_name(o0_sched_current()), "first") == 0,
           "earlier queued thread should run first");
    PASS();
}

static void test_blocking(void) {
    TEST("blocking switches away");
    reset_scheduler();

    struct o0_thread *waiter = make_thread("waiter", 0);
    o0_sched_enqueue(waiter);

    struct o0_thread *idle = o0_sched_current();
    o0_sched_block(O0_BLOCK_SLEEP);
    ASSERT(o0_sched_current() == waiter, "blocked thread should yield the CPU");
    ASSERT(idle->state == O0_THREAD_BLOCKED, "idle thread should be blocked");
    ASSERT(idle->block_reason == O0_BLOCK_SLEEP, "block reason not recorded");

    o0_thread_wake(idle);
    ASSERT(idle->state == O0_THREAD_READY, "woken thread should be ready");
    ASSERT(o0_sched_ready_count() == 1, "woken thread should be queued");
    PASS();
}

static void test_tick_and_preemption(void) {
    TEST("tick and preemption");
    reset_scheduler();

    uint64_t before = o0_sched_ticks();
    o0_sched_tick();
    ASSERT(o0_sched_ticks() == before + 1, "tick counter should advance");
    ASSERT(thread_tick_calls == 1, "sleeper scan should run on every tick");

    struct o0_thread *runner = make_thread("runner", 0);
    o0_sched_enqueue(runner);
    o0_sched_yield();
    ASSERT(o0_sched_current() == runner, "runner should be current");

    /* Preemption off: a higher-priority thread waits. */
    struct o0_thread *urgent = make_thread("urgent", 50);
    o0_sched_enqueue(urgent);
    o0_sched_tick();
    ASSERT(o0_sched_current() == runner, "preemption is disabled: no switch expected");

    /* Preemption on: the higher-priority thread takes over immediately. */
    o0_sched_set_preemption(true);
    o0_sched_tick();
    ASSERT(o0_sched_current() == urgent, "higher priority thread should preempt");
    PASS();
}

static void test_per_cpu_migration(void) {
    TEST("per-CPU queues and ready migration");
    reset_scheduler();

    struct o0_thread *a = make_thread("a", 0);
    struct o0_thread *b = make_thread("b", 0);
    o0_sched_enqueue(a);
    o0_sched_enqueue(b);
    ASSERT(o0_sched_ready_count_cpu(0) == 2, "both threads should start on CPU0");

    ASSERT(o0_thread_migrate(b, 1) == O0_OK, "ready migration failed");
    ASSERT(b->cpu == 1, "migration did not update affinity");
    ASSERT(o0_sched_ready_count_cpu(0) == 1, "source queue not decremented");
    ASSERT(o0_sched_ready_count_cpu(1) == 1, "target queue not incremented");

    ASSERT(o0_thread_migrate(a, 1) == O0_OK,
           "second ready migration failed");
    ASSERT(o0_sched_ready_count_cpu(0) == 0, "source queue should be empty");
    ASSERT(o0_sched_ready_count_cpu(1) == 2, "target queue should own both threads");
    ASSERT(runqueue_valid(0) && runqueue_valid(1),
           "runqueue links/count/state disagree after migration");
    ASSERT(thread_queue_occurrences(a) == 1 && thread_queue_occurrences(b) == 1,
           "migration must leave exactly one queue membership");

    /* Execute CPU1's queue independently; CPU0 must retain its own current. */
    struct o0_thread *cpu0_current = o0_sched_current();
    active_cpu = 1;
    ASSERT(o0_sched_ready_count_cpu(1) == 2,
           "CPU1 queue should retain both migrated threads");
    active_cpu = 0;
    ASSERT(o0_sched_current() == cpu0_current, "CPU1 switch corrupted CPU0 current");
    PASS();
}

static void test_running_migration_handoff(void) {
    TEST("running migration hands execution back to source CPU");

    /* Local migration: the running thread must leave CPU0 before it is
     * published on CPU1. */
    reset_scheduler();
    struct o0_thread *local = make_thread("local-running", 0);
    o0_sched_enqueue(local);
    o0_sched_yield();
    ASSERT(o0_sched_current() == local, "local worker should be running on CPU0");
    ASSERT(o0_sched_migrate(local, 1) == O0_OK, "local running migration failed");
    ASSERT(o0_sched_current() == &boot_thread,
           "source CPU must switch away from migrated thread");
    ASSERT(local->cpu == 1 && local->on_runqueue,
           "local migration must publish thread on target queue");
    ASSERT(runqueue_valid(0) && runqueue_valid(1),
           "local migration left a running thread on a ready queue");
    ASSERT(thread_queue_occurrences(local) == 1,
           "local migration must preserve unique queue membership");

    /* Remote migration: simulate the target CPU receiving the reschedule IPI
     * and relinquishing its running thread to CPU0. */
    reset_scheduler();
    struct o0_thread *remote = make_thread("remote-running", 0);
    remote->cpu = 1;
    runqueues[1].current = &ap_idle[1];
    o0_cpu_local[1].current = (uint64_t)(uintptr_t)&ap_idle[1];
    o0_sched_enqueue(remote);
    active_cpu = 1;
    o0_sched_yield();
    ASSERT(o0_sched_current() == remote, "worker should start on CPU1");

    active_cpu = 0;
    ipi_result = O0_EIO;
    ASSERT(o0_sched_migrate(remote, 0) == O0_EAGAIN,
           "failed remote IPI should report deferred migration");
    ASSERT(o0_cpu_local[1].resched_pending == 1,
           "source CPU must retain a timer fallback request");

    active_cpu = 1;
    o0_sched_set_preemption(true);
    o0_sched_tick();
    ASSERT(o0_sched_current() == &ap_idle[1],
           "source AP must switch away from migrated thread");
    ASSERT(remote->cpu == 0 && remote->on_runqueue,
           "remote thread must be queued on destination CPU0");
    ASSERT(runqueue_valid(0),
           "CPU0 runqueue invariant failed after running migration");
    ASSERT(runqueue_valid(1),
           "CPU1 runqueue invariant failed after running migration");
    ASSERT(thread_queue_occurrences(remote) == 1,
           "running migration must preserve unique queue membership");
    ASSERT(o0_sched_ready_count_cpu(0) == 1,
           "destination queue must contain the migrated thread");
    active_cpu = 0;
    PASS();
}

#define P3_CONCURRENT_THREADS 8u
#define P3_MIGRATORS 3u
#define P3_MIGRATION_ROUNDS 1000u

static struct o0_thread *p3_threads[P3_CONCURRENT_THREADS];
static volatile uint32_t p3_migration_failures;

static void *p3_migrator(void *opaque) {
    uintptr_t id = (uintptr_t)opaque;
    active_cpu = (uint32_t)id + 1u;
    for (uint32_t round = 0; round < P3_MIGRATION_ROUNDS; ++round) {
        for (uint32_t i = 0; i < P3_CONCURRENT_THREADS; ++i) {
            uint32_t index = (i + (uint32_t)id) % P3_CONCURRENT_THREADS;
            uint32_t target = (round + i + (uint32_t)id) % O0_MAX_CPUS;
            o0_status st;
            uint32_t retries = 0;
            do {
                st = o0_sched_migrate(p3_threads[index], target);
                if (st == O0_EAGAIN) {
                    ++retries;
                    sched_yield();
                }
            } while (st == O0_EAGAIN && retries < 100u);
            if (st != O0_OK) {
                __atomic_add_fetch(&p3_migration_failures, 1u, __ATOMIC_RELAXED);
            }
        }
    }
    return NULL;
}

static void *p3_balancer(void *opaque) {
    (void)opaque;
    active_cpu = 0;
    for (uint32_t i = 0; i < 400u; ++i) {
        o0_sched_tick();
    }
    return NULL;
}

static void test_concurrent_queue_ownership(void) {
    TEST("concurrent migration and balancing preserve unique queue ownership");
    reset_scheduler();
    p3_migration_failures = 0;

    for (uint32_t i = 0; i < P3_CONCURRENT_THREADS; ++i) {
        char name[24];
        snprintf(name, sizeof(name), "parallel-%u", i);
        p3_threads[i] = make_thread(name, 0);
        o0_sched_enqueue(p3_threads[i]);
    }

    pthread_t migrators[P3_MIGRATORS];
    pthread_t balancer;
    for (uintptr_t i = 0; i < P3_MIGRATORS; ++i) {
        ASSERT(pthread_create(&migrators[i], NULL, p3_migrator, (void *)i) == 0,
               "failed to create migration worker");
    }
    ASSERT(pthread_create(&balancer, NULL, p3_balancer, NULL) == 0,
           "failed to create load balancer worker");

    for (uint32_t i = 0; i < P3_MIGRATORS; ++i) pthread_join(migrators[i], NULL);
    pthread_join(balancer, NULL);

    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        ASSERT(o0_cpu_local[cpu].lock_depth == 0,
               "runqueue locks leaked from a simulated CPU lock stack");
    }
    ASSERT(p3_migration_failures == 0,
           "concurrent migration returned an unexpected status");
    uint32_t total = 0;
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        ASSERT(runqueue_valid(cpu), "runqueue invariant failed under concurrency");
        total += o0_sched_ready_count_cpu(cpu);
    }
    ASSERT(total == P3_CONCURRENT_THREADS,
           "concurrent migration lost or duplicated ready threads");
    for (uint32_t i = 0; i < P3_CONCURRENT_THREADS; ++i) {
        ASSERT(p3_threads[i]->state == O0_THREAD_READY &&
               p3_threads[i]->on_runqueue &&
               thread_queue_occurrences(p3_threads[i]) == 1,
               "thread does not have exactly one valid runqueue owner");
    }
    PASS();
}

static void test_remote_enqueue_ipi_fallback(void) {
    TEST("remote enqueue requests reschedule and preserves pending on IPI failure");
    reset_scheduler();

    struct o0_thread *remote = make_thread("remote", 0);
    remote->cpu = 1;
    ipi_result = O0_EIO;
    o0_sched_enqueue(remote);

    ASSERT(o0_sched_ready_count_cpu(1) == 1,
           "remote thread must be published to target runqueue");
    ASSERT(ipi_calls == 1, "remote enqueue must send one reschedule IPI");
    ASSERT(o0_cpu_local[1].resched_pending == 1,
           "failed IPI delivery must leave a timer-retry marker");
    ASSERT(runqueue_valid(1) && thread_queue_occurrences(remote) == 1,
           "remote enqueue violated queue membership invariants");

    /* Model an initialized AP idle context and verify the next local timer
     * services the pending bit even though the IPI transport failed. */
    runqueues[1].current = &ap_idle[1];
    o0_cpu_local[1].current = (uint64_t)(uintptr_t)&ap_idle[1];
    active_cpu = 1;
    o0_sched_set_preemption(true);
    o0_sched_tick();
    ASSERT(o0_sched_current() == remote,
           "timer fallback did not schedule the remote-ready thread");
    ASSERT(!remote->on_runqueue,
           "selected thread must leave the ready queue");
    active_cpu = 0;
    PASS();
}

static void test_blocked_thread_migration(void) {
    TEST("blocked thread placement follows its next wakeup");
    reset_scheduler();

    struct o0_thread *blocked = make_thread("blocked", 0);
    blocked->state = O0_THREAD_BLOCKED;
    ASSERT(o0_sched_migrate(blocked, 2) == O0_OK,
           "blocked thread migration failed");
    ASSERT(blocked->cpu == 2 && !blocked->on_runqueue,
           "blocked thread must move without entering a ready queue");

    __atomic_store_n(&blocked->state, O0_THREAD_READY, __ATOMIC_RELEASE);
    o0_sched_enqueue(blocked);
    ASSERT(blocked->on_runqueue && o0_sched_ready_count_cpu(2) == 1,
           "subsequent wakeup must enqueue on the migrated CPU");
    ASSERT(runqueue_valid(2), "blocked wakeup created an invalid runqueue entry");
    PASS();
}

static void test_load_balance_moves_ready_work(void) {
    TEST("load balancing moves ready work to idle CPU");
    reset_scheduler();

    struct o0_thread *a = make_thread("lb-a", 0);
    struct o0_thread *b = make_thread("lb-b", 0);
    struct o0_thread *c = make_thread("lb-c", 0);
    o0_sched_enqueue(a);
    o0_sched_enqueue(b);
    o0_sched_enqueue(c);
    ASSERT(o0_sched_ready_count_cpu(0) == 3, "initial BSP queue should contain three threads");

    for (uint32_t i = 0; i < 10; ++i) o0_sched_tick();
    ASSERT(o0_sched_ready_count_cpu(1) == 1,
           "periodic balancing should move one ready thread to CPU1");
    ASSERT(o0_sched_ready_count_cpu(0) == 2,
           "source queue should retain two ready threads");
    ASSERT(a->cpu == 1 || b->cpu == 1 || c->cpu == 1,
           "migrated thread CPU ownership was not updated");
    ASSERT(runqueue_valid(0) && runqueue_valid(1),
           "runqueue invariant failed after balancing");
    PASS();
}

static void test_timeslice_rotation(void) {
    TEST("timeslice rotation");
    reset_scheduler();

    struct o0_thread *a = make_thread("a", 0);
    struct o0_thread *b = make_thread("b", 0);
    o0_sched_enqueue(a);
    o0_sched_enqueue(b);
    o0_sched_yield();
    ASSERT(o0_sched_current() == a, "a should run first");

    o0_sched_set_preemption(true);
    uint32_t switched_to_b = 0;
    for (uint32_t i = 0; i < 10; ++i) {
        o0_sched_tick();
        if (o0_sched_current() == b) {
            switched_to_b = 1;
            break;
        }
    }
    ASSERT(switched_to_b == 1, "equal-priority threads should rotate on timeslice");
    PASS();
}

int main(void) {
    printf("Ozero scheduler unit tests\n\n");

    test_priority_selection();
    test_fifo_within_priority();
    test_blocking();
    test_per_cpu_migration();
    test_blocked_thread_migration();
    test_load_balance_moves_ready_work();
    test_remote_enqueue_ipi_fallback();
    test_running_migration_handoff();
    test_concurrent_queue_ownership();
    test_tick_and_preemption();
    test_timeslice_rotation();

    printf("\n%d test(s) run, %d failure(s)\n", tests_run, failures);
    return failures == 0 ? 0 : 1;
}
