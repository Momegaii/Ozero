/* Ozero kernel - per-CPU scheduler.
 *
 * Each CPU owns a ready queue and a current thread. The selection rule uses
 * weighted fair queuing: threads accumulate virtual runtime (vruntime) weighted
 * by their nice value, and the thread with the smallest vruntime runs next.
 * This provides proportional CPU allocation while preserving priority bands.
 * The BSP tick advances global time and scans sleepers; every CPU's local-APIC
 * tick preempts that CPU.
 *
 * Kernel threads may migrate between CPUs. A new user thread is placed on the
 * online CPU with an installed TSS/IST (tss_ready) that has the smallest ready
 * queue; ties are broken round robin, so a process's threads spread across all
 * processors and a busy CPU is not given more work. This is load-aware
 * placement, not pure round robin. Load balancing may then move a user thread
 * to another ready CPU.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ozero/cpu.h"
#include "ozero/cpu_local.h"
#include "ozero/gdt.h"
#include "ozero/irq.h"
#include "ozero/lapic.h"
#include "ozero/mm.h"
#include "ozero/status.h"
#include "ozero/sync.h"
#include "ozero/types.h"

#include "serial.h"

#include "thread_internal.h"

#define O0_DEFAULT_TIMESLICE 5u
#define O0_DEFAULT_HZ 100u

/* Nice values map to weights: weight = 1024 / (1.25^nice).
 * Nice -20 (highest priority) -> weight ~88761
 * Nice 0 (default) -> weight 1024
 * Nice +19 (lowest priority) -> weight ~15
 */
static const uint32_t nice_to_weight[40] = {
    88761, 71755, 58036, 46967, 37989, 30696, 24820, 20055, 16201, 13081,
    10547,  8508,  6863,  5534,  4457,  3590,  2891,  2326,  1870,  1503,
    1208,    970,   779,   626,   502,   403,   324,   260,   209,   168,
     135,    108,    87,    70,    56,    45,    36,    29,    23,    18
};

#define WEIGHT_IDLE 1u

/* Virtual runtime granularity: scaled by 1024 to avoid floating point. */
#define VRUNTIME_SCALE 1024u

extern void x86_64_context_switch(uint64_t *save_rsp, uint64_t new_rsp);

/* Threads that left this CPU but cannot be put in a run queue yet.
 *
 * A thread that calls the switch is still executing until the context switch
 * completes, so putting it in a queue there would let another CPU pick it and
 * run the same stack twice. Instead the CPU records it here and the thread
 * that starts on this CPU publishes it. The recording CPU is the only CPU that
 * pushes or pops, so a small counter ring is enough; the push happens with
 * interrupts disabled and the pop masks interrupts. */
#define O0_DEFERRED_MAX 4u

struct o0_runqueue {
    o0_spinlock_t lock;
    struct o0_thread *head;
    struct o0_thread *tail;
    uint32_t count;
    struct o0_thread *current;
    uint64_t min_vruntime; /* Minimum vruntime in this queue */
    struct o0_thread *deferred[O0_DEFERRED_MAX];
    uint32_t deferred_head;
    uint32_t deferred_tail;
    /* Non-zero while this CPU is between publishing the incoming thread and
     * actually running on its stack. A second entry means an interrupt
     * re-entered the scheduler and two threads would share one stack. */
    uint32_t switch_depth;
};

static struct o0_thread boot_thread;
static struct o0_thread ap_idle[O0_MAX_CPUS];
static struct o0_runqueue runqueues[O0_MAX_CPUS];

static uint64_t ticks;
static uint32_t tick_hz = O0_DEFAULT_HZ;

/* Total context switches on every CPU. Only the benchmark and the status path
 * read it; it is not used for scheduling decisions. */
static uint64_t switch_count;
static uint64_t cpu_switch_count[O0_MAX_CPUS];

/* Benchmark isolation: the balancer is turned off for the measurement window
 * so a two-thread workload stays on one CPU. */
static bool balancing_enabled = true;

/* Round-robin cursor used as the tie-break when several CPUs have the same
 * ready-queue depth. Placement is load-aware: the least busy eligible CPU
 * wins; the cursor only breaks ties. */
static uint32_t next_user_cpu;

/* CPU that received the previous new user thread. The tie-break prefers a
 * different core from this one, so two threads do not share an SMT core while
 * another core is idle. */
static uint32_t last_user_cpu;

/* Set once a ring-3 thread has run on that CPU. This is the boot evidence that
 * user threads are no longer pinned to the boot processor. */
static bool user_seen_on_cpu[O0_MAX_CPUS];

/* Per-CPU tick accounting. The CPU that owns the tick updates its own slot, so
 * no cross-CPU lock is needed and a reader only needs atomic loads. A tick is
 * idle when that CPU's idle thread is current; this is the same rule Windows
 * uses when it adds the idle thread's time to processor idle time. */
static uint64_t cpu_total_ticks[O0_MAX_CPUS];
static uint64_t cpu_idle_ticks[O0_MAX_CPUS];
static bool preemption_enabled;
static bool scheduler_ready;

/* Load balancing: run every N ticks to redistribute threads across CPUs. */
#define LB_INTERVAL_TICKS 10u
static uint64_t last_lb_tick;

static uint32_t cpu_index(void) {
    uint32_t cpu = o0_cpu_index();
    return cpu < O0_MAX_CPUS ? cpu : 0u;
}

/* Chooses the run-queue slot for a new thread. Kernel threads keep the boot
 * processor. A user thread goes to the online CPU with an installed per-CPU
 * TSS/IST that has the smallest ready queue; ties are broken round robin, so
 * successive threads of one process still land on different CPUs when their
 * loads are equal. Falls back to the boot processor when no CPU can take a
 * ring-3 thread. This is load-aware placement, not pure round robin. */
uint32_t o0_sched_place_new(struct o0_thread *thread) {
    if (thread == NULL || !thread->user) {
        return 0u;
    }

    /* Collect the CPUs that can run a ring-3 thread. */
    uint32_t eligible[O0_MAX_CPUS];
    uint32_t nelig = 0u;
    for (uint32_t cpu = 0u; cpu < O0_MAX_CPUS; ++cpu) {
        if (__atomic_load_n(&o0_cpu_local[cpu].online, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        if (__atomic_load_n(&o0_cpu_local[cpu].tss_ready, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        eligible[nelig++] = cpu;
    }
    if (nelig == 0u) {
        return 0u;
    }

    /* Find the smallest ready-queue depth among eligible CPUs. */
    uint32_t min_count = UINT32_MAX;
    for (uint32_t i = 0u; i < nelig; ++i) {
        uint32_t count = o0_sched_ready_count_cpu(eligible[i]);
        if (count < min_count) {
            min_count = count;
        }
    }

    /* Break ties in round-robin order, starting from the placement cursor.
     * First pass prefers a core that is not the one used by the previous
     * placement (SMT siblings share execution units); second pass accepts any
     * eligible CPU when only a sibling is left. */
    uint32_t start = __atomic_load_n(&next_user_cpu, __ATOMIC_RELAXED);
    uint32_t chosen = eligible[0];
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        bool prefer_other_core = pass == 0u;
        bool found = false;
        for (uint32_t offset = 0u; offset < O0_MAX_CPUS; ++offset) {
            uint32_t cpu = (start + offset) % O0_MAX_CPUS;
            bool is_eligible = false;
            for (uint32_t i = 0u; i < nelig; ++i) {
                if (eligible[i] == cpu) {
                    is_eligible = true;
                    break;
                }
            }
            if (!is_eligible) {
                continue;
            }
            if (o0_sched_ready_count_cpu(cpu) != min_count) {
                continue;
            }
            if (prefer_other_core && o0_cpu_share_core(last_user_cpu, cpu)) {
                continue;
            }
            chosen = cpu;
            found = true;
            break;
        }
        if (found) {
            break;
        }
    }

    last_user_cpu = chosen;
    __atomic_store_n(&next_user_cpu, (chosen + 1u) % O0_MAX_CPUS,
                     __ATOMIC_RELAXED);
    return chosen;
}

static uint32_t thread_weight(struct o0_thread *thread) {
    if (thread->priority <= O0_THREAD_PRIORITY_IDLE) {
        return WEIGHT_IDLE;
    }
    int nice = 0;
    if (thread->priority > 0) {
        /* Positive priority maps to negative nice (higher weight). */
        nice = -thread->priority;
        if (nice < -20) nice = -20;
    } else {
        /* Negative priority maps to positive nice (lower weight). */
        nice = -thread->priority;
        if (nice > 19) nice = 19;
    }
    return nice_to_weight[nice + 20];
}

static uint64_t calc_delta_vruntime(uint64_t delta_exec, uint32_t weight) {
    if (weight == 0) weight = 1;
    return (delta_exec * VRUNTIME_SCALE * 1024u) / weight;
}

static void init_idle(struct o0_thread *thread, uint32_t cpu) {
    *thread = (struct o0_thread){0};
    thread->id = cpu == 0u ? 0u : 0x80000000u + cpu;
    thread->state = O0_THREAD_RUNNING;
    thread->priority = O0_THREAD_PRIORITY_IDLE;
    thread->preemptible = false;
    thread->timeslice = O0_DEFAULT_TIMESLICE;
    thread->cpu = cpu;
    thread->vruntime = 0;
    thread->weight = WEIGHT_IDLE;
    const char *base = cpu == 0u ? "idle" : "ap-idle";
    size_t i = 0;
    while (base[i] != '\0' && i + 1u < sizeof(thread->name)) {
        thread->name[i] = base[i];
        ++i;
    }
    if (cpu != 0u && i + 1u < sizeof(thread->name)) {
        thread->name[i++] = (char)('0' + (cpu % 10u));
    }
    thread->name[i] = '\0';
}

void o0_sched_init(void) {
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        o0_spin_init_ordered(&runqueues[cpu].lock, 0u);
        runqueues[cpu].head = NULL;
        runqueues[cpu].tail = NULL;
        runqueues[cpu].count = 0;
        runqueues[cpu].current = NULL;
        runqueues[cpu].min_vruntime = 0;
        for (uint32_t i = 0; i < O0_DEFERRED_MAX; ++i) {
            runqueues[cpu].deferred[i] = NULL;
        }
        runqueues[cpu].deferred_head = 0;
        runqueues[cpu].deferred_tail = 0;
        runqueues[cpu].switch_depth = 0;
        init_idle(cpu == 0u ? &boot_thread : &ap_idle[cpu], cpu);
    }
    runqueues[0].current = &boot_thread;
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        __atomic_store_n(&cpu_total_ticks[cpu], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu_idle_ticks[cpu], 0u, __ATOMIC_RELAXED);
    }
    ticks = 0;
    last_lb_tick = 0;
    next_user_cpu = 0;
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        __atomic_store_n(&user_seen_on_cpu[cpu], false, __ATOMIC_RELAXED);
    }
    preemption_enabled = false;
    scheduler_ready = true;
}

struct o0_thread *o0_sched_current(void) {
    struct o0_thread *thread = runqueues[cpu_index()].current;
    return thread != NULL ? thread : &boot_thread;
}

uint32_t o0_sched_ready_count(void) {
    uint32_t total = 0;
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        total += o0_sched_ready_count_cpu(cpu);
    }
    return total;
}

uint32_t o0_sched_ready_count_cpu(uint32_t cpu) {
    if (cpu >= O0_MAX_CPUS) {
        return 0u;
    }
    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&runqueues[cpu].lock);
    uint32_t count = runqueues[cpu].count;
    o0_spin_unlock(&runqueues[cpu].lock);
    o0_irq_restore(irq);
    return count;
}

/* Threads this CPU has retired but not yet published. Zero means no thread is
 * waiting for a joiner or the detached reaper. */
uint32_t o0_sched_deferred_depth(uint32_t cpu) {
    if (cpu >= O0_MAX_CPUS) {
        return 0u;
    }
    uint32_t head = __atomic_load_n(&runqueues[cpu].deferred_head,
                                    __ATOMIC_ACQUIRE);
    uint32_t tail = __atomic_load_n(&runqueues[cpu].deferred_tail,
                                    __ATOMIC_ACQUIRE);
    return head - tail;
}

uint32_t o0_sched_switch_depth(uint32_t cpu) {
    if (cpu >= O0_MAX_CPUS) {
        return 0u;
    }
    return __atomic_load_n(&runqueues[cpu].switch_depth, __ATOMIC_ACQUIRE);
}

/* True when every online CPU has finished its switches and published every
 * retirement. A thread-free CPU still returns true; this checks the scheduler's
 * own bookkeeping, not the thread table. */
bool o0_sched_quiescent(void) {
    for (uint32_t cpu = 0u; cpu < O0_MAX_CPUS; ++cpu) {
        if (__atomic_load_n(&o0_cpu_local[cpu].online, __ATOMIC_ACQUIRE) == 0) {
            continue;
        }
        if (o0_sched_deferred_depth(cpu) != 0u ||
            o0_sched_switch_depth(cpu) != 0u) {
            return false;
        }
    }
    return true;
}

uint64_t o0_sched_ticks(void) {
    return ticks;
}

uint64_t o0_sched_switch_count(void) {
    return __atomic_load_n(&switch_count, __ATOMIC_ACQUIRE);
}

uint64_t o0_sched_cpu_switch_count(uint32_t cpu) {
    if (cpu >= O0_MAX_CPUS) {
        return 0u;
    }
    return __atomic_load_n(&cpu_switch_count[cpu], __ATOMIC_ACQUIRE);
}

void o0_sched_set_balancing(bool enabled) {
    __atomic_store_n(&balancing_enabled, enabled, __ATOMIC_RELEASE);
}

bool o0_sched_balancing_enabled(void) {
    return __atomic_load_n(&balancing_enabled, __ATOMIC_ACQUIRE);
}

void o0_sched_set_hz(uint32_t hz) {
    if (hz != 0) {
        tick_hz = hz;
    }
}

uint32_t o0_sched_hz(void) {
    return tick_hz;
}

void o0_sched_set_preemption(bool enabled) {
    preemption_enabled = enabled;
}

bool o0_sched_preemption_enabled(void) {
    return preemption_enabled;
}

void o0_sched_note_resume(struct o0_thread *thread) {
    if (thread != NULL) {
        thread->timeslice = O0_DEFAULT_TIMESLICE;
        thread->state = O0_THREAD_RUNNING;
        thread->weight = thread_weight(thread);
    }
}

void o0_sched_enqueue(struct o0_thread *thread) {
    if (thread == NULL) {
        return;
    }
    uint32_t cpu = thread->cpu;
    if (cpu >= O0_MAX_CPUS) {
        cpu = 0u;
    }
    if (thread->user) {
        struct o0_cpu_local *local = &o0_cpu_local[cpu];
        if (__atomic_load_n(&local->tss_ready, __ATOMIC_ACQUIRE) == 0) {
            cpu = 0u;
        }
    }
    thread->cpu = cpu;
    thread->next_ready = NULL;
    thread->weight = thread_weight(thread);
    if (thread->vruntime == 0) {
        /* New thread starts at the queue's min_vruntime for fairness. */
        thread->vruntime = runqueues[cpu].min_vruntime;
    }
    struct o0_runqueue *rq = &runqueues[cpu];
    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&rq->lock);
    if (rq->tail == NULL) {
        rq->head = thread;
        rq->tail = thread;
    } else {
        rq->tail->next_ready = thread;
        rq->tail = thread;
    }
    ++rq->count;
    if (thread->vruntime < rq->min_vruntime) {
        rq->min_vruntime = thread->vruntime;
    }
    o0_spin_unlock(&rq->lock);
    o0_irq_restore(irq);
}

/* Pick thread with smallest vruntime. Ties broken by priority, then FIFO. */
static struct o0_thread *pick_next_locked(uint32_t cpu) {
    struct o0_runqueue *rq = &runqueues[cpu];
    struct o0_thread *best = rq->head;
    if (best == NULL) {
        return NULL;
    }
    for (struct o0_thread *t = rq->head->next_ready; t != NULL; t = t->next_ready) {
        if (t->vruntime < best->vruntime ||
            (t->vruntime == best->vruntime && t->priority > best->priority)) {
            best = t;
        }
    }
    return best;
}

static struct o0_thread *pick_next(uint32_t cpu) {
    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&runqueues[cpu].lock);
    struct o0_thread *best = pick_next_locked(cpu);
    o0_spin_unlock(&runqueues[cpu].lock);
    o0_irq_restore(irq);
    return best;
}

static bool remove_ready_locked(uint32_t cpu, struct o0_thread *target) {
    struct o0_runqueue *rq = &runqueues[cpu];
    struct o0_thread *prev = NULL;
    for (struct o0_thread *t = rq->head; t != NULL; t = t->next_ready) {
        if (t == target) {
            if (prev == NULL) {
                rq->head = t->next_ready;
            } else {
                prev->next_ready = t->next_ready;
            }
            if (rq->tail == t) {
                rq->tail = prev;
            }
            t->next_ready = NULL;
            if (rq->count > 0) {
                --rq->count;
            }
            return true;
        }
        prev = t;
    }
    return false;
}

/* Returns false when the thread is no longer queued: another CPU has already
 * claimed it for its own switch, and moving it would let two CPUs run it. */
static bool remove_ready(uint32_t cpu, struct o0_thread *target) {
    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&runqueues[cpu].lock);
    bool removed = remove_ready_locked(cpu, target);
    o0_spin_unlock(&runqueues[cpu].lock);
    o0_irq_restore(irq);
    return removed;
}

static struct o0_thread *take_next(uint32_t cpu) {
    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&runqueues[cpu].lock);
    struct o0_thread *next = pick_next_locked(cpu);
    if (next != NULL) {
        remove_ready_locked(cpu, next);
        /* Claim it under the same lock, so a migrate on another CPU sees
         * RUNNING and takes the IPI path instead of queueing it again. */
        next->state = O0_THREAD_RUNNING;
        if (runqueues[cpu].head != NULL) {
            runqueues[cpu].min_vruntime = runqueues[cpu].head->vruntime;
            for (struct o0_thread *t = runqueues[cpu].head->next_ready; t != NULL; t = t->next_ready) {
                if (t->vruntime < runqueues[cpu].min_vruntime) {
                    runqueues[cpu].min_vruntime = t->vruntime;
                }
            }
        } else {
            runqueues[cpu].min_vruntime = 0;
        }
    }
    o0_spin_unlock(&runqueues[cpu].lock);
    o0_irq_restore(irq);
    return next;
}

static struct o0_thread *idle_for(uint32_t cpu) {
    return cpu == 0u ? &boot_thread : &ap_idle[cpu];
}

/* Record a thread that has stopped running on this CPU. Its state must already
 * be READY (it will be queued) or EXITED (it will only be marked off-CPU). */
static void retire(uint32_t cpu, struct o0_thread *thread) {
    if (thread == NULL) {
        return;
    }
    struct o0_runqueue *rq = &runqueues[cpu];
    uint32_t head = rq->deferred_head;
    if (head - rq->deferred_tail >= O0_DEFERRED_MAX) {
        /* Every push is followed by a publish on the same CPU, so this means
         * the publication path was bypassed. Dropping the thread would leave a
         * joiner waiting forever; stop with the state instead. */
        __asm__ volatile ("cli" : : : "memory");
        o0_serial_puts("OZERO: PANIC deferred ring overflow cpu=");
        o0_serial_dec(cpu);
        o0_serial_puts(" head=");
        o0_serial_dec(head);
        o0_serial_puts(" tail=");
        o0_serial_dec(rq->deferred_tail);
        o0_serial_puts(" thread=");
        o0_serial_dec(thread->id);
        o0_serial_puts(" state=");
        o0_serial_dec(thread->state);
        o0_serial_putc('\n');
        for (;;) {
            __asm__ volatile ("hlt" : : : "memory");
        }
    }
    rq->deferred[head % O0_DEFERRED_MAX] = thread;
    __atomic_store_n(&rq->deferred_head, head + 1u, __ATOMIC_RELEASE);
}

/* The context switch cannot be re-entered: the CPU would publish a second
 * thread as current and overwrite the first one's saved stack pointer with a
 * live frame. Report the state instead of corrupting two threads. */
static O0_NORETURN void switch_reentry_panic(uint32_t cpu,
                                             struct o0_thread *prev,
                                             struct o0_thread *next) {
    __asm__ volatile ("cli" : : : "memory");
    o0_serial_puts("OZERO: PANIC context switch re-entered cpu=");
    o0_serial_dec(cpu);
    o0_serial_puts(" prev=");
    o0_serial_hex((uint64_t)(uintptr_t)prev);
    o0_serial_puts(" next=");
    o0_serial_hex((uint64_t)(uintptr_t)next);
    o0_serial_puts(" depth=");
    o0_serial_dec(runqueues[cpu].switch_depth);
    o0_serial_putc('\n');
    for (;;) {
        __asm__ volatile ("hlt" : : : "memory");
    }
}

/* Publish every thread this CPU retired. Called by the thread that is running
 * here now, so the retired threads have definitely left their stacks. */
void o0_sched_publish_deferred(void) {
    uint32_t cpu = cpu_index();
    struct o0_runqueue *rq = &runqueues[cpu];
    o0_irq_state_t irq = o0_irq_save();
    for (;;) {
        uint32_t tail = rq->deferred_tail;
        if (tail == __atomic_load_n(&rq->deferred_head, __ATOMIC_ACQUIRE)) {
            break;
        }
        struct o0_thread *thread = rq->deferred[tail % O0_DEFERRED_MAX];
        rq->deferred[tail % O0_DEFERRED_MAX] = NULL;
        __atomic_store_n(&rq->deferred_tail, tail + 1u, __ATOMIC_RELEASE);
        if (thread == NULL) {
            continue;
        }
        /* Decide from the state first. The off-CPU mark is the last write to
         * this thread: after it a joiner or the detached reaper may free the
         * slot at any time, so nothing may touch the thread afterwards. */
        uint32_t state = __atomic_load_n(&thread->state, __ATOMIC_ACQUIRE);
        if (state == O0_THREAD_READY) {
            o0_sched_enqueue(thread);
            continue;
        }
        if (state == O0_THREAD_BLOCKED) {
            /* Publish "off stack" first, so a waker that runs from here on
             * queues the thread directly instead of recording a wake. Then
             * take any wake that was recorded while it was still switching. */
            uint32_t prev = __atomic_fetch_or(&thread->wake_state,
                                              O0_WAKE_OFFPUB, __ATOMIC_ACQ_REL);
            __atomic_store_n(&thread->off_cpu, true, __ATOMIC_RELEASE);
            if ((prev & O0_WAKE_PENDING) != 0u) {
                __atomic_fetch_and(&thread->wake_state, ~O0_WAKE_PENDING,
                                   __ATOMIC_ACQ_REL);
                thread->state = O0_THREAD_READY;
                thread->block_reason = O0_BLOCK_NONE;
                o0_sched_enqueue(thread);
            }
            continue;
        }
        __atomic_store_n(&thread->off_cpu, true, __ATOMIC_RELEASE);
    }
    o0_irq_restore(irq);
}

static void switch_to(struct o0_thread *next) {
    uint32_t cpu = cpu_index();
    struct o0_runqueue *rq = &runqueues[cpu];
    struct o0_thread *prev = rq->current;
    if (next == NULL || next == prev) {
        return;
    }

    /* The whole switch is one critical section. `rq->current` has to name the
     * incoming thread before the stack changes, so an interrupt delivered in
     * that window would see a thread that is not running, preempt it, and save
     * this CPU's live frame into its `rsp` - two threads would then share one
     * stack. Interrupts stay masked until this thread is resumed; the frame it
     * resumes in restores the flags it had before it switched away. */
    o0_irq_state_t irq = o0_irq_save();
    if (rq->switch_depth != 0u) {
        switch_reentry_panic(cpu, prev, next);
    }
    rq->switch_depth = 1u;

    next->state = O0_THREAD_RUNNING;
    next->timeslice = O0_DEFAULT_TIMESLICE;
    rq->current = next;

    o0_as_t *target = (next->proc != NULL && next->proc->as != NULL)
                          ? next->proc->as
                          : o0_as_kernel();
    if (target != NULL && o0_as_active() != target) {
        o0_as_activate(target);
    }
    if (next->kernel_stack_top != 0) {
        o0_arch_set_rsp0(next->kernel_stack_top);
    }
    o0_cpu_local[cpu].current = (uint64_t)(uintptr_t)next;
    __atomic_store_n(&next->off_cpu, false, __ATOMIC_RELEASE);
    __atomic_fetch_and(&next->wake_state, ~O0_WAKE_OFFPUB, __ATOMIC_ACQ_REL);

    if (next->user &&
        !__atomic_exchange_n(&user_seen_on_cpu[cpu], true, __ATOMIC_RELAXED)) {
        o0_serial_puts("OZERO: ring3 thread on cpu=");
        o0_serial_dec(cpu);
        o0_serial_puts("\n");
    }

    __atomic_add_fetch(&switch_count, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&cpu_switch_count[cpu], 1u, __ATOMIC_RELAXED);
    x86_64_context_switch(&prev->rsp, next->rsp);

    /* This CPU resumed us: whatever it retired before the switch has left its
     * stack and can now be queued or handed to a joiner. The thread may have
     * been migrated while it was off-CPU, so the marker to clear belongs to the
     * CPU running now, not to the one this frame started on. */
    uint32_t resumed_cpu = cpu_index();
    if (resumed_cpu >= O0_MAX_CPUS) {
        resumed_cpu = cpu;
    }
    runqueues[resumed_cpu].switch_depth = 0u;
    o0_irq_restore(irq);
    o0_sched_publish_deferred();
}

/* A fresh thread never returns from the switch_to() frame that started it, so
 * it clears the depth marker itself. Interrupts are still masked here; the
 * trampoline enables them after it publishes. */
void o0_sched_switch_landed(void) {
    uint32_t cpu = cpu_index();
    if (cpu < O0_MAX_CPUS) {
        runqueues[cpu].switch_depth = 0u;
    }
}

/* One iteration of a CPU's idle loop. Shared by the boot processor and the
 * APs, and exercised directly by the host scheduler test, which is why the
 * context switch must mask interrupts itself rather than rely on the loop. */
void o0_sched_idle_step(void) {
    struct o0_thread *next = take_next(cpu_index());
    if (next == NULL) {
        o0_cpu_idle();
        return;
    }
    switch_to(next);
}

void o0_sched_yield(void) {
    if (!scheduler_ready) {
        return;
    }
    o0_irq_state_t irq = o0_irq_save();
    uint32_t cpu = cpu_index();
    struct o0_thread *me = runqueues[cpu].current;
    struct o0_thread *idle = idle_for(cpu);

    /* The thread was moved to another CPU while it runs here. It must leave
     * this CPU before the target CPU can publish and run it. */
    if (me != NULL && me->cpu != cpu && me->state == O0_THREAD_RUNNING) {
        if (me != idle) {
            me->state = O0_THREAD_READY;
            retire(cpu, me);
            switch_to(idle);
        }
        o0_irq_restore(irq);
        return;
    }

    struct o0_thread *next = take_next(cpu);

    if (next == NULL) {
        /* A blocked or exited thread cannot stay here, because the CPU has no
         * other work; park on the idle thread so the retire is published. */
        if (me == NULL || me == idle || me->state == O0_THREAD_RUNNING) {
            o0_irq_restore(irq);
            return;
        }
        if (me->state == O0_THREAD_EXITED) {
            retire(cpu, me);
        }
        switch_to(idle);
        o0_irq_restore(irq);
        return;
    }

    if (me != NULL && me->state == O0_THREAD_RUNNING) {
        me->state = O0_THREAD_READY;
        retire(cpu, me);
    } else if (me != NULL && me->state == O0_THREAD_EXITED) {
        /* The joiner waits for this before it frees the kernel stack. */
        retire(cpu, me);
    }

    switch_to(next);
    o0_irq_restore(irq);
}

void o0_sched_block(uint32_t reason) {
    o0_irq_state_t irq = o0_irq_save();
    uint32_t cpu = cpu_index();
    struct o0_thread *me = runqueues[cpu].current;
    if (me == NULL) {
        o0_irq_restore(irq);
        return;
    }
    /* A waker may have run between the caller's condition check and here.
     * Consume that wake instead of sleeping through it. */
    if ((__atomic_fetch_and(&me->wake_state, ~O0_WAKE_PENDING, __ATOMIC_ACQ_REL) &
         O0_WAKE_PENDING) != 0u) {
        o0_irq_restore(irq);
        return;
    }
    me->state = O0_THREAD_BLOCKED;
    me->block_reason = reason;
    me->timeslice = O0_DEFAULT_TIMESLICE;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* A waker that read RUNNING just before the store above records the wake
     * instead of queueing this thread, so the state cannot have changed. The
     * check is kept as the fence for that reasoning. */
    if (__atomic_load_n(&me->state, __ATOMIC_ACQUIRE) != O0_THREAD_BLOCKED) {
        o0_irq_restore(irq);
        return;
    }

    struct o0_thread *next = take_next(cpu);
    if (next == NULL) {
        struct o0_thread *idle = idle_for(cpu);
        if (me != idle) {
            next = idle;
        } else {
            me->state = O0_THREAD_RUNNING;
            me->block_reason = O0_BLOCK_NONE;
            me->off_cpu = false;
            o0_irq_restore(irq);
            return;
        }
    }

    /* Retire before switching: the publisher runs after this thread has left
     * its stack and sets O0_WAKE_OFFPUB, which is what makes it safe for a
     * waker on another CPU to queue it. */
    retire(cpu, me);
    switch_to(next);
    o0_irq_restore(irq);
}

static void load_balance(void) {
    uint32_t online = o0_cpu_local_online_count();
    if (online <= 1) return;
    if (!__atomic_load_n(&balancing_enabled, __ATOMIC_ACQUIRE)) return;

    /* Find busiest and least busy CPUs. */
    uint32_t busiest = 0, least = 0;
    uint32_t max_count = 0, min_count = UINT32_MAX;
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        if (__atomic_load_n(&o0_cpu_local[cpu].online, __ATOMIC_ACQUIRE) == 0) continue;
        uint32_t count = o0_sched_ready_count_cpu(cpu);
        if (count > max_count) {
            max_count = count;
            busiest = cpu;
        }
        if (count < min_count) {
            min_count = count;
            least = cpu;
        }
    }

    /* Only balance if imbalance exceeds threshold. */
    if (max_count <= min_count + 1) return;

    /* Steal one thread from busiest to least busy. */
    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&runqueues[busiest].lock);
    struct o0_thread *victim = runqueues[busiest].head;
    if (victim != NULL && victim->state == O0_THREAD_READY) {
        /* Prefer a kernel thread. A user thread may move only to a CPU whose
         * TSS/IST is installed, because enqueue would send it back otherwise. */
        struct o0_thread *t = victim;
        while (t != NULL && t->user) {
            t = t->next_ready;
        }
        if (t != NULL) {
            victim = t;
        } else if (__atomic_load_n(&o0_cpu_local[least].tss_ready,
                                    __ATOMIC_ACQUIRE) == 0) {
            o0_spin_unlock(&runqueues[busiest].lock);
            o0_irq_restore(irq);
            return;
        }

        remove_ready_locked(busiest, victim);
        victim->cpu = least;
        o0_spin_unlock(&runqueues[busiest].lock);
        o0_irq_restore(irq);

        o0_sched_enqueue(victim);
    } else {
        o0_spin_unlock(&runqueues[busiest].lock);
        o0_irq_restore(irq);
    }
}

/* Called from a timer interrupt on the CPU that owns the tick. Never enables
 * interrupts by itself. */
void o0_sched_tick(void) {
    uint32_t cpu = cpu_index();
    __atomic_add_fetch(&cpu_total_ticks[cpu], 1u, __ATOMIC_RELAXED);
    struct o0_thread *cur = runqueues[cpu].current;
    if (cur == NULL || cur == idle_for(cpu)) {
        __atomic_add_fetch(&cpu_idle_ticks[cpu], 1u, __ATOMIC_RELAXED);
    } else {
        /* Per-thread time: the CPU that took the tick is the only writer for
         * the thread it was running, so no cross-CPU lock is needed. */
        __atomic_add_fetch(&cur->cpu_ticks, 1u, __ATOMIC_RELAXED);
    }
    /* Every CPU reaps its own zombies on its own tick. Reaping from the idle
     * loop alone strands a detached thread that exits on a CPU which then
     * stays busy, and the BSP cannot free another CPU's stack safely. */
    o0_thread_reap_detached();

    if (cpu == 0u) {
        ++ticks;
        o0_thread_tick(ticks);

        /* Periodic load balancing on BSP. */
        if (ticks - last_lb_tick >= LB_INTERVAL_TICKS) {
            last_lb_tick = ticks;
            load_balance();
        }
    }

    if (!preemption_enabled) {
        return;
    }
    struct o0_thread *me = runqueues[cpu].current;
    if (me == NULL || !me->preemptible) {
        return;
    }

    /* Account virtual runtime for the current thread. */
    uint64_t delta_exec = VRUNTIME_SCALE; /* 1 tick of execution */
    me->vruntime += calc_delta_vruntime(delta_exec, me->weight ? me->weight : 1);

    struct o0_thread *best = pick_next(cpu);
    if (best == NULL) {
        return;
    }

    /* Preempt if another thread has significantly less vruntime. */
    if (best->vruntime + VRUNTIME_SCALE < me->vruntime ||
        (best->vruntime == me->vruntime && best->priority > me->priority)) {
        o0_sched_yield();
    }
}

void o0_sched_resched_ipi(void) {
    struct o0_cpu_local *local = o0_cpu_local_current();
    if (local != NULL) {
        __atomic_store_n(&local->resched_pending, 0u, __ATOMIC_RELEASE);
    }
    o0_sched_yield();
}

o0_status o0_sched_migrate(struct o0_thread *thread, uint32_t target_cpu) {
    if (!scheduler_ready || thread == NULL || target_cpu >= O0_MAX_CPUS) {
        return O0_EINVAL;
    }
    if (target_cpu >= o0_cpu_count() ||
        __atomic_load_n(&o0_cpu_local[target_cpu].online, __ATOMIC_ACQUIRE) == 0) {
        return O0_EINVAL;
    }
    if (thread->user &&
        __atomic_load_n(&o0_cpu_local[target_cpu].tss_ready, __ATOMIC_ACQUIRE) == 0) {
        /* The target cannot take a ring-3 thread yet (ADR 0015 test plan 6). */
        return O0_EBUSY;
    }

    o0_irq_state_t irq = o0_irq_save();
    uint32_t old_cpu = thread->cpu;
    if (old_cpu >= O0_MAX_CPUS) {
        o0_irq_restore(irq);
        return O0_EINVAL;
    }
    if (thread->state == O0_THREAD_READY) {
        if (old_cpu == target_cpu) {
            o0_irq_restore(irq);
            return O0_OK;
        }
        if (remove_ready(old_cpu, thread)) {
            thread->cpu = target_cpu;
            thread->vruntime = runqueues[target_cpu].min_vruntime;
            o0_sched_enqueue(thread);
            o0_irq_restore(irq);
            return O0_OK;
        }
        /* Not on the queue any more: the old CPU has claimed it and is about to
         * run it. It is effectively running, so use the running path. */
    }
    if (thread->state == O0_THREAD_RUNNING) {
        thread->cpu = target_cpu;
        if (old_cpu == cpu_index()) {
            o0_irq_restore(irq);
            o0_sched_yield();
            return O0_OK;
        }
        struct o0_cpu_local *remote = &o0_cpu_local[old_cpu];
        if (remote->online == 0u) {
            thread->cpu = old_cpu;
            o0_irq_restore(irq);
            return O0_EINVAL;
        }
        __atomic_store_n(&remote->resched_pending, 1u, __ATOMIC_RELEASE);
        o0_status st = o0_lapic_send_ipi(remote->apic_id, O0_LAPIC_IPI_VECTOR);
        if (st != O0_OK) {
            __atomic_store_n(&remote->resched_pending, 0u, __ATOMIC_RELEASE);
            thread->cpu = old_cpu;
            o0_irq_restore(irq);
            return st;
        }
    } else {
        o0_irq_restore(irq);
        return O0_EINVAL;
    }
    o0_irq_restore(irq);
    return O0_OK;
}

void o0_sched_ap_start(uint32_t cpu, uint64_t stack_top) {
    if (cpu == 0u || cpu >= O0_MAX_CPUS) {
        for (;;) {
            __asm__ volatile ("cli; hlt" ::: "memory");
        }
    }
    struct o0_thread *idle = &ap_idle[cpu];
    idle->kernel_stack_top = stack_top;
    idle->state = O0_THREAD_RUNNING;
    idle->weight = WEIGHT_IDLE;
    idle->vruntime = 0;
    runqueues[cpu].current = idle;
    runqueues[cpu].min_vruntime = 0;
    o0_cpu_local[cpu].current = (uint64_t)(uintptr_t)idle;
    __atomic_store_n(&preemption_enabled, true, __ATOMIC_RELEASE);
    __asm__ volatile ("sti" : : : "memory");

    for (;;) {
        o0_thread_reap_detached();
        o0_sched_idle_step();
    }
}

bool o0_sched_cpu_usage(uint32_t cpu, struct o0_cpu_usage *out) {
    if (cpu >= O0_MAX_CPUS || out == NULL) {
        return false;
    }
    uint64_t total = __atomic_load_n(&cpu_total_ticks[cpu], __ATOMIC_ACQUIRE);
    uint64_t idle = __atomic_load_n(&cpu_idle_ticks[cpu], __ATOMIC_ACQUIRE);
    if (idle > total) {
        idle = total;
    }
    out->total_ticks = total;
    out->idle_ticks = idle;
    out->busy_permille = total == 0u
                             ? 0u
                             : (uint32_t)(((total - idle) * 1000u) / total);
    out->ready = o0_sched_ready_count_cpu(cpu);
    out->online = __atomic_load_n(&o0_cpu_local[cpu].online, __ATOMIC_ACQUIRE);
    return true;
}

void o0_sched_report_cpu_usage(void) {
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        struct o0_cpu_usage usage;
        if (!o0_sched_cpu_usage(cpu, &usage)) {
            continue;
        }
        if (usage.online == 0u && usage.total_ticks == 0u) {
            o0_serial_puts("OZERO: cpu usage cpu=");
            o0_serial_dec(cpu);
            o0_serial_puts(" online=0\n");
            continue;
        }
        o0_serial_puts("OZERO: cpu usage cpu=");
        o0_serial_dec(cpu);
        o0_serial_puts(" online=");
        o0_serial_dec(usage.online ? 1u : 0u);
        o0_serial_puts(" ticks=");
        o0_serial_dec(usage.total_ticks);
        o0_serial_puts(" idle=");
        o0_serial_dec(usage.idle_ticks);
        o0_serial_puts(" busy=");
        o0_serial_dec(usage.busy_permille / 10u);
        o0_serial_puts("% ready=");
        o0_serial_dec(usage.ready);
        o0_serial_puts("\n");
    }
}

/* Prints raw scheduler-owned pointers and counters only. This routine is
 * called after an exception, so it must not trust GS-derived CPU identity or
 * dereference a possibly corrupted current/deferred thread pointer. */
void o0_sched_debug_report(void) {
    o0_serial_puts("OZERO: sched syms yield=");
    o0_serial_hex((uint64_t)(uintptr_t)(void *)&o0_sched_yield);
    o0_serial_puts(" publish=");
    o0_serial_hex((uint64_t)(uintptr_t)(void *)&o0_sched_publish_deferred);
    o0_serial_puts(" switch=");
    o0_serial_hex((uint64_t)(uintptr_t)(void *)&switch_to);
    o0_serial_puts(" take=");
    o0_serial_hex((uint64_t)(uintptr_t)(void *)&take_next);
    o0_serial_puts(" rq=");
    o0_serial_hex((uint64_t)(uintptr_t)(void *)&runqueues[0]);
    o0_serial_puts(" idle=");
    o0_serial_hex((uint64_t)(uintptr_t)(void *)&boot_thread);
    o0_serial_puts("\n");
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        struct o0_runqueue *rq = &runqueues[cpu];
        uint32_t head = __atomic_load_n(&rq->deferred_head, __ATOMIC_ACQUIRE);
        uint32_t tail = __atomic_load_n(&rq->deferred_tail, __ATOMIC_ACQUIRE);
        o0_serial_puts("OZERO: sched rq_cpu=");
        o0_serial_dec(cpu);
        o0_serial_puts(" rq_addr=");
        o0_serial_hex((uint64_t)(uintptr_t)rq);
        o0_serial_puts(" current=");
        o0_serial_hex((uint64_t)(uintptr_t)rq->current);
        o0_serial_puts(" head=");
        o0_serial_dec(head);
        o0_serial_puts(" tail=");
        o0_serial_dec(tail);
        o0_serial_puts(" deferred=");
        for (uint32_t i = 0; i < O0_DEFERRED_MAX; ++i) {
            if (i != 0u) o0_serial_puts(",");
            o0_serial_hex((uint64_t)(uintptr_t)rq->deferred[i]);
        }
        o0_serial_puts("\n");
    }
}

O0_NORETURN void o0_sched_start(void) {
    o0_irq_state_t irq = o0_irq_save();
    preemption_enabled = true;
    o0_irq_restore(irq);
    __asm__ volatile ("sti" : : : "memory");

    for (;;) {
        o0_sched_idle_step();
    }
}
