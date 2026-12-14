/* Ozero kernel - scheduler unit test (host build).
 *
 * kernel/src/sched.c is included with the architecture pieces stubbed out, so
 * the selection, accounting and preemption rules run on the host without any
 * real context switching.
 *
 * Run it with `make test`.
 */

#include <stdbool.h>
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
#include "../kernel/src/serial.h"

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

/* The host build has no CPUID topology; every CPU looks like its own core. */
bool o0_cpu_share_core(uint32_t a, uint32_t b) {
    (void)a;
    (void)b;
    return false;
}

uint32_t o0_cpu_index(void) { return 0; }
uint32_t o0_cpu_count(void) { return O0_MAX_CPUS; }
o0_status o0_lapic_send_ipi(uint32_t apic_id, uint32_t vector) {
    (void)apic_id;
    (void)vector;
    return O0_OK;
}
struct o0_cpu_local *o0_cpu_local_current(void) { return &o0_cpu_local[0]; }
uint32_t o0_cpu_local_online_count(void) { return 1; }

void o0_spin_init(o0_spinlock_t *lock) {
    lock->locked = 0;
    lock->order = 0;
}
void o0_spin_init_ordered(o0_spinlock_t *lock, uint32_t order) {
    lock->locked = 0;
    lock->order = order;
}
void o0_spin_lock(o0_spinlock_t *lock) { lock->locked = 1; }
void o0_spin_unlock(o0_spinlock_t *lock) { lock->locked = 0; }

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

/* Serial output is inert here; the scheduler only prints on a fault report. */
void o0_serial_putc(char c) { (void)c; }
void o0_serial_puts(const char *s) { (void)s; }
void o0_serial_dec(uint64_t v) { (void)v; }
void o0_serial_hex(uint64_t v) { (void)v; }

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
    switches = 0;
    idle_calls = 0;
    thread_tick_calls = 0;
    for (uint32_t i = 0; i < O0_MAX_CPUS; ++i) {
        o0_cpu_local[i].online = 1;
        o0_cpu_local[i].tss_ready = 0;
        o0_cpu_local[i].cpu_index = i;
        o0_cpu_local[i].current = 0;
    }
    o0_sched_init();
    o0_sched_set_hz(100);
    o0_sched_set_preemption(false);
}

static void test_priority_selection(void) {
    TEST("priority selection");
    reset_scheduler();

    struct o0_thread *low = make_thread("low", 0);
    struct o0_thread *high = make_thread("high", 10);
    struct o0_thread *mid = make_thread("mid", 5);

    o0_sched_enqueue(low);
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

    /* The idle thread is current here, so this tick counts as idle time. */
    struct o0_cpu_usage usage;
    ASSERT(o0_sched_cpu_usage(0, &usage), "usage for CPU0 should be available");
    ASSERT(usage.total_ticks == 1, "one tick should be accounted");
    ASSERT(usage.idle_ticks == 1, "an idle tick should be accounted as idle");
    ASSERT(usage.busy_permille == 0, "an idle tick is not busy time");
    ASSERT(!o0_sched_cpu_usage(O0_MAX_CPUS, &usage), "out-of-range CPU must fail");

    struct o0_thread *runner = make_thread("runner", 0);
    o0_sched_enqueue(runner);
    o0_sched_yield();
    ASSERT(o0_sched_current() == runner, "runner should be current");

    /* Preemption off: a higher-priority thread waits. */
    struct o0_thread *urgent = make_thread("urgent", 50);
    o0_sched_enqueue(urgent);
    o0_sched_tick();
    ASSERT(o0_sched_current() == runner, "preemption is disabled: no switch expected");
    ASSERT(runner->cpu_ticks == 1, "one tick of per-thread CPU time expected");

    /* A kernel thread was current for that tick, so it counts as busy time. */
    ASSERT(o0_sched_cpu_usage(0, &usage), "usage for CPU0 should be available");
    ASSERT(usage.total_ticks == 2, "two ticks should be accounted");
    ASSERT(usage.idle_ticks == 1, "only the first tick was idle");
    ASSERT(usage.busy_permille == 500, "half of the ticks should be busy");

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

    ASSERT(o0_thread_migrate(a, 1) == O0_ENOTSUP ||
           o0_thread_migrate(a, 1) == O0_OK, "migration result invalid");
    PASS();
}

static void test_migration_rejects_dequeued_thread(void) {
    TEST("migration rejects thread already dequeued by source CPU");
    reset_scheduler();

    struct o0_thread *running = make_thread("dequeued", 0);
    struct o0_thread *queued = make_thread("queued", 0);
    o0_sched_enqueue(running);
    o0_sched_enqueue(queued);

    /* Model the interval after take_next removes a thread but before
     * switch_to marks it RUNNING. Its state is still READY, but it is no
     * longer owned by the source runqueue and must not be enqueued twice. */
    ASSERT(take_next(0) == running,
           "source CPU should dequeue the first thread");
    ASSERT(running->state == O0_THREAD_READY,
           "test must exercise the dequeue/switch state transition window");
    ASSERT(o0_thread_migrate(running, 1) == O0_EBUSY,
           "migration must reject a READY thread absent from its source queue");
    ASSERT(running->cpu == 0,
           "failed migration must preserve source CPU ownership");
    ASSERT(o0_sched_ready_count_cpu(0) == 1,
           "source queue should retain only the other queued thread");
    ASSERT(o0_sched_ready_count_cpu(1) == 0,
           "dequeued thread must not be duplicated on destination queue");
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

static void test_user_thread_placement(void) {
    TEST("user thread placement across CPUs");
    reset_scheduler();

    /* No CPU has a TSS/IST: a user thread must stay on CPU0. */
    struct o0_thread *first = make_thread("u0", 0);
    first->user = true;
    ASSERT(o0_sched_place_new(first) == 0u,
           "user thread must stay on CPU0 without tss_ready");

    for (uint32_t i = 0; i < O0_MAX_CPUS; ++i) {
        o0_cpu_local[i].tss_ready = 1;
    }
    ASSERT(o0_sched_place_new(first) == 0u, "first user thread should take CPU0");
    struct o0_thread *second = make_thread("u1", 0);
    second->user = true;
    struct o0_thread *third = make_thread("u2", 0);
    third->user = true;
    ASSERT(o0_sched_place_new(second) == 1u, "second user thread should take CPU1");
    ASSERT(o0_sched_place_new(third) == 2u, "third user thread should take CPU2");

    /* A kernel thread is not spread: it still starts on CPU0. */
    struct o0_thread *kernel = make_thread("k", 0);
    ASSERT(o0_sched_place_new(kernel) == 0u, "kernel thread must stay on CPU0");

    /* A user thread may not migrate to a CPU without a TSS/IST. */
    o0_cpu_local[3].tss_ready = 0;
    second->cpu = 0;
    o0_sched_enqueue(second);
    ASSERT(o0_thread_migrate(second, 3) == O0_EBUSY,
           "migration to a CPU without tss_ready must be refused");
    PASS();
}

int main(void) {
    printf("Ozero scheduler unit tests\n\n");

    test_priority_selection();
    test_fifo_within_priority();
    test_blocking();
    test_per_cpu_migration();
    test_migration_rejects_dequeued_thread();
    test_tick_and_preemption();
    test_timeslice_rotation();
    test_user_thread_placement();

    printf("\n%d test(s) run, %d failure(s)\n", tests_run, failures);
    return failures == 0 ? 0 : 1;
}
