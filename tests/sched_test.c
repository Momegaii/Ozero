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

/* The host build models the interrupt flag and delivers a simulated timer tick
 * from inside x86_64_context_switch(). A real switch runs with interrupts
 * masked, so a tick must never be observed there: that is the regression this
 * test guards. */
static bool host_if_enabled;
static bool host_tick_armed;
static bool host_arm_ready_thread;
static bool host_probe_switch_if;
static uint32_t switch_entry_if_enabled;
static uint32_t ticks_in_switch;
static uint32_t nested_switches;
static uint32_t host_in_switch;
static uint64_t host_fake_sp;
static struct o0_thread *host_late_thread;

void x86_64_context_switch(uint64_t *save_rsp, uint64_t new_rsp) {
    /* Pretend the switch happened: record it so the test can assert on it. */
    (void)new_rsp;
    ++switches;
    if (host_in_switch != 0u) {
        ++nested_switches;
    }
    if (host_if_enabled) {
        ++switch_entry_if_enabled;
    }
    ++host_in_switch;
    *save_rsp = ++host_fake_sp;

    if (host_arm_ready_thread && host_late_thread != NULL) {
        /* Another CPU makes a thread ready on this queue just as this CPU
         * starts the switch. */
        host_arm_ready_thread = false;
        o0_sched_enqueue(host_late_thread);
    }
    if (host_probe_switch_if) {
        /* Probe only: report the interrupt state instead of delivering a tick,
         * so a broken build fails the assertion instead of corrupting the
         * host model. */
    } else if (host_tick_armed && host_if_enabled) {
        host_tick_armed = false;
        ++ticks_in_switch;
        o0_sched_tick();
    }
    --host_in_switch;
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

o0_irq_state_t o0_irq_save(void) {
    bool previous = host_if_enabled;
    host_if_enabled = false;
    return previous ? 1u : 0u;
}

void o0_irq_restore(o0_irq_state_t state) {
    host_if_enabled = state != 0u;
}

/* Threads are represented by plain structures here; only the pieces the
 * scheduler touches are implemented. */
const char *o0_thread_name(const o0_thread_t *thread) {
    return thread != NULL ? thread->name : "";
}

/* Mirrors kernel/src/thread.c: only a blocked thread that has already left its
 * stack may be queued; anything else records the wake for the transition to
 * consume. */
void o0_thread_wake(struct o0_thread *thread) {
    if (thread == NULL) {
        return;
    }
    if (thread->state == O0_THREAD_BLOCKED &&
        (thread->wake_state & O0_WAKE_OFFPUB) != 0u) {
        thread->state = O0_THREAD_READY;
        thread->block_reason = O0_BLOCK_NONE;
        o0_sched_enqueue(thread);
        return;
    }
    thread->wake_state |= O0_WAKE_PENDING;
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
    host_if_enabled = true;
    host_tick_armed = false;
    host_arm_ready_thread = false;
    host_probe_switch_if = false;
    switch_entry_if_enabled = 0;
    ticks_in_switch = 0;
    nested_switches = 0;
    host_in_switch = 0;
    host_fake_sp = 0;
    host_late_thread = NULL;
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

    o0_status again = o0_thread_migrate(a, 1);
    ASSERT(again == O0_ENOTSUP || again == O0_OK, "migration result invalid");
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

static void test_switch_atomicity(void) {
    TEST("context switch masks interrupts");
    reset_scheduler();

    /* The idle loop picks `next`. While the CPU is between publishing `next`
     * as current and running on its stack, another CPU makes `late` ready and
     * a timer tick arrives. If the switch did not mask interrupts, the tick
     * would preempt the thread that is not yet running, re-enter the
     * scheduler, and save this CPU's live frame into `next->rsp`. */
    struct o0_thread *next = make_thread("next", 0);
    next->vruntime = 5000;
    struct o0_thread *late = make_thread("late", 0);
    late->vruntime = 100;
    o0_sched_enqueue(next);
    host_late_thread = late;
    host_arm_ready_thread = true;
    host_tick_armed = true;
    host_probe_switch_if = true;
    o0_sched_set_preemption(true);

    o0_sched_idle_step();

    ASSERT(switch_entry_if_enabled == 0,
           "the context switch was entered with interrupts enabled");
    ASSERT(ticks_in_switch == 0, "a timer tick ran inside the context switch");
    ASSERT(nested_switches == 0, "the scheduler re-entered the context switch");
    ASSERT(next->rsp == 0x1000,
           "the incoming thread's saved stack pointer was overwritten");
    ASSERT(o0_sched_current() == next,
           "the thread that was switched to must be current");
    ASSERT(next->state == O0_THREAD_RUNNING,
           "the incoming thread must be running");
    ASSERT(o0_sched_ready_count_cpu(0) == 1,
           "only the late thread should be queued");
    PASS();
}

/* A wake that arrives before the target reaches o0_sched_block() must not be
 * lost. The waker records it in wake_state, and the block consumes it and
 * returns without sleeping. */
static void test_pending_wake(void) {
    TEST("wake before block is not lost");
    reset_scheduler();

    struct o0_thread *target = make_thread("target", 0);
    o0_sched_enqueue(target);
    o0_sched_yield();
    ASSERT(o0_sched_current() == target, "target should be running");

    /* Another CPU wakes it while it is still RUNNING: nothing to enqueue yet. */
    uint32_t ready_before = o0_sched_ready_count();
    o0_thread_wake(target);
    ASSERT(target->state == O0_THREAD_RUNNING,
           "a running thread must not be made ready by a wake");
    ASSERT(o0_sched_ready_count() == ready_before,
           "a wake must not queue a thread that is already running");

    /* The target now blocks. The recorded wake has to be consumed instead of
     * sleeping through it, or the waker's signal is lost forever. */
    o0_sched_block(O0_BLOCK_MUTEX);
    ASSERT(o0_sched_current() == target,
           "a pending wake must keep the thread running");
    ASSERT(target->state == O0_THREAD_RUNNING,
           "the thread must not be left blocked after a pending wake");
    ASSERT((target->wake_state & O0_WAKE_PENDING) == 0u,
           "the pending wake must be consumed");
    PASS();
}

/* The other half of the handshake: once a blocked thread is published as
 * off-stack, a wake queues it directly instead of recording a wake that nobody
 * would consume. */
static void test_wake_after_publish(void) {
    TEST("blocked thread is queued once it is off its stack");
    reset_scheduler();

    struct o0_thread *waiter = make_thread("waiter", 0);
    o0_sched_enqueue(waiter);
    struct o0_thread *blocker = o0_sched_current();
    o0_sched_block(O0_BLOCK_SLEEP);
    ASSERT(o0_sched_current() == waiter, "the waiter should be running");
    ASSERT(blocker->state == O0_THREAD_BLOCKED, "blocker should be blocked");
    ASSERT((blocker->wake_state & O0_WAKE_OFFPUB) != 0u,
           "the publisher must mark the blocked thread off-stack");

    o0_thread_wake(blocker);
    ASSERT(blocker->state == O0_THREAD_READY,
           "an off-stack blocked thread must be made ready by a wake");
    ASSERT(o0_sched_ready_count() == 1u, "the woken thread must be queued");
    PASS();
}

int main(void) {
    printf("Ozero scheduler unit tests\n\n");

    test_priority_selection();
    test_fifo_within_priority();
    test_blocking();
    test_per_cpu_migration();
    test_tick_and_preemption();
    test_timeslice_rotation();
    test_user_thread_placement();
    test_switch_atomicity();
    test_pending_wake();
    test_wake_after_publish();

    printf("\n%d test(s) run, %d failure(s)\n", tests_run, failures);
    return failures == 0 ? 0 : 1;
}
