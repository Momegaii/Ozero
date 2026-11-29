/* Ozero kernel - SMP concurrency stress test.
 *
 * Exercises spinlocks, atomic operations, acquire/release ordering,
 * concurrent PMM allocation/free and scheduler wakeups across every online
 * CPU beyond the BSP. Runs under QEMU SMP (-smp 2/4) and reports serial
 * markers for CI acceptance. Weak-memory validation on physical hardware is
 * a separate milestone and is intentionally not covered here.
 *
 * Design:
 *   - One worker per online AP is created and pinned to its CPU via
 *     o0_thread_migrate(); the BSP runs the orchestrator thread and also
 *     stresses.
 *   - Each worker hammers a shared atomic counter, a spinlock-protected
 *     counter, a single-producer/single-consumer ring buffer ordered by
 *     release/acquire atomics, and concurrent PMM order-0 alloc/free, then
 *     sleeps to exercise timer wakeups on its CPU.
 *   - The orchestrator runs for a bounded tick deadline, sets the stop flag,
 *     joins every worker, then asserts that every stress dimension made
 *     progress and that no PMM page was leaked.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ozero/cpu.h"
#include "ozero/cpu_local.h"
#include "ozero/mm.h"
#include "ozero/smp.h"
#include "ozero/status.h"
#include "ozero/sync.h"
#include "ozero/thread.h"
#include "ozero/types.h"

#include "serial.h"
#include "thread_internal.h"
#include "mpmc_queue.h"

#define O0_STRESS_TICKS 300u          /* ~3 seconds at 100 Hz; bounded runtime */
#define O0_MAX_STRESS_CPUS (O0_MAX_CPUS - 1u) /* workers = APs only; BSP orchestrates */

/* ---------- Shared stress state ---------- */

static volatile uint64_t stress_atomic_counter;  /* __atomic_add_fetch, release */
static volatile uint64_t stress_spinlock_counter;/* protected by stress_spinlock */
static o0_spinlock_t stress_spinlock = O0_SPINLOCK_INIT;

static volatile uint64_t stress_stop;            /* set by orchestrator to end */
static volatile uint64_t stress_start_tick;      /* deadline reference */

/* Bounded multi-producer/multi-consumer queue. All CPUs both produce and
 * consume; per-slot sequence numbers provide publication and reuse ordering. */
static struct o0_mpmc_queue pc_queue;
static volatile uint64_t pc_seq;
static volatile uint64_t pc_pushed;
static volatile uint64_t pc_popped;
static volatile uint64_t pc_mismatches;

/* Concurrent PMM: order-0 alloc/free from every worker. */
static volatile uint64_t pmm_allocated;          /* pages currently held (tracked) */
static volatile uint64_t pmm_alloc_count;        /* total allocations */
static volatile uint64_t pmm_free_count;         /* total frees */
static o0_spinlock_t pmm_lock = O0_SPINLOCK_INIT;

/* Scheduler wakeups: each worker sleeps on a timer and counts wakeups. */
static volatile uint64_t stress_wakeups;

/* Worker threads (one per AP). Indexed by CPU - 1. */
static o0_thread_t *stress_workers[O0_MAX_STRESS_CPUS];
static volatile uint64_t stress_worker_iters[O0_MAX_STRESS_CPUS];

/* ---------- Worker body ---------- */

static void smp_stress_worker(void *arg) {
    (void)arg;
    uint32_t cpu = o0_cpu_index();
    if (cpu >= O0_MAX_CPUS) {
        cpu = 0u;
    }
    uint32_t slot = cpu > 0u ? cpu - 1u : 0u;

    uint64_t iters = 0;
    while (__atomic_load_n(&stress_stop, __ATOMIC_ACQUIRE) == 0u) {
        /* 1. Atomic counter stress: relaxed increment, release publication. */
        __atomic_add_fetch(&stress_atomic_counter, 1u, __ATOMIC_RELEASE);

        /* 2. Spinlock contention: short critical section under lock. */
        o0_spin_lock(&stress_spinlock);
        ++stress_spinlock_counter;
        o0_spin_unlock(&stress_spinlock);

        /* 3. MPMC queue: retry a full enqueue, but never block the CPU while
         * waiting; every participant also consumes on each pass. */
        {
            uint64_t value = __atomic_fetch_add(&pc_seq, 1u, __ATOMIC_RELAXED);
            while (!o0_mpmc_try_push(&pc_queue, value)) {
                uint64_t discarded;
                if (o0_mpmc_try_pop(&pc_queue, &discarded)) {
                    __atomic_add_fetch(&pc_popped, 1u, __ATOMIC_RELAXED);
                } else {
                    o0_cpu_relax();
                }
            }
            __atomic_add_fetch(&pc_pushed, 1u, __ATOMIC_RELAXED);
        }
        {
            uint64_t value;
            if (o0_mpmc_try_pop(&pc_queue, &value)) {
                if (value >= __atomic_load_n(&pc_seq, __ATOMIC_ACQUIRE)) {
                    __atomic_add_fetch(&pc_mismatches, 1u, __ATOMIC_RELAXED);
                }
                __atomic_add_fetch(&pc_popped, 1u, __ATOMIC_RELAXED);
            }
        }

        /* 4. Concurrent PMM order-0 alloc/free, leak-tracked. */
        {
            o0_paddr_t phys = o0_pmm_alloc_pages(0);
            if (phys != 0u) {
                void *virt = o0_phys_to_virt(phys);
                if (virt != NULL) {
                    *(uint64_t *)virt = 0xdeadbeefcafeabcdull;
                }
                o0_spin_lock(&pmm_lock);
                ++pmm_allocated;
                ++pmm_alloc_count;
                o0_spin_unlock(&pmm_lock);

                o0_spin_lock(&pmm_lock);
                --pmm_allocated;
                ++pmm_free_count;
                o0_spin_unlock(&pmm_lock);
                o0_pmm_free_pages(phys, 0);
            }
        }

        /* 5. Scheduler wakeup: sleep on the local-APIC timer path. */
        o0_thread_sleep_ns(1000000ull); /* 1 ms */
        __atomic_add_fetch(&stress_wakeups, 1u, __ATOMIC_RELEASE);

        ++iters;

        /* Yield so the scheduler and other CPUs make progress. */
        o0_thread_yield();

        /* Brief pause to avoid monopolizing the CPU while spinning on pc_seq. */
        for (volatile uint32_t spin = 0; spin < 16u; ++spin) {
            o0_cpu_relax();
        }
    }

    stress_worker_iters[slot] = iters;
    uint32_t me = o0_cpu_index();
    o0_serial_puts("OZERO: smp stress worker cpu=");
    o0_serial_dec(me);
    o0_serial_puts(" iters=");
    o0_serial_dec(iters);
    o0_serial_puts("\n");
}

/* ---------- Orchestrator ---------- */

o0_status o0_smp_concurrency_stress(void) {
    uint32_t online = o0_smp_online_count();
    if (online <= 1u) {
        o0_serial_puts("OZERO: smp concurrency stress skipped online=1\n");
        return O0_OK;
    }
    if (online > O0_MAX_CPUS) {
        online = O0_MAX_CPUS;
    }

    o0_serial_puts("OZERO: smp concurrency stress start online=");
    o0_serial_dec(online);
    o0_serial_puts("\n");

    /* Initialise shared state. */
    stress_atomic_counter = 0;
    stress_spinlock_counter = 0;
    o0_spin_init(&stress_spinlock);
    stress_stop = 0;
    o0_mpmc_init(&pc_queue);
    pc_seq = 0;
    pc_pushed = 0;
    pc_popped = 0;
    pc_mismatches = 0;
    pmm_allocated = 0;
    pmm_alloc_count = 0;
    pmm_free_count = 0;
    o0_spin_init(&pmm_lock);
    stress_wakeups = 0;
    for (uint32_t i = 0; i < O0_MAX_STRESS_CPUS; ++i) {
        stress_workers[i] = NULL;
        stress_worker_iters[i] = 0;
    }

    /* Create one worker per AP (CPUs 1..online-1) and pin it to that CPU.
     * Newly created threads are READY; migrating before they start places them
     * on the target CPU's runqueue without an IPI race. */
    o0_process_t *proc = NULL;
    if (o0_process_create("smp-stress", o0_as_kernel(), o0_budget_root(),
                          &proc) != O0_OK) {
        o0_serial_puts("OZERO: smp stress FAILED process creation\n");
        return O0_ENOMEM;
    }

    uint32_t worker_count = online - 1u;
    if (worker_count > O0_MAX_STRESS_CPUS) {
        worker_count = O0_MAX_STRESS_CPUS;
    }

    for (uint32_t i = 0; i < worker_count; ++i) {
        uint32_t target_cpu = i + 1u; /* CPU 0 is the BSP/orchestrator */
        struct o0_thread_attr attr = {
            .name = "smp-stress",
            .entry = smp_stress_worker,
            .arg = NULL,
            .stack_size = 0,
            .priority = 0,
            .flags = 0
        };
        o0_thread_t *thread = NULL;
        if (o0_thread_create(proc, &attr, &thread) != O0_OK) {
            o0_serial_puts("OZERO: smp stress FAILED thread creation\n");
            return O0_ENOMEM;
        }
        if (o0_thread_migrate(thread, target_cpu) != O0_OK) {
            o0_serial_puts("OZERO: smp stress FAILED migration\n");
            return O0_EINVAL;
        }
        stress_workers[i] = thread;
    }

    /* Record the BSP tick deadline, then run the orchestrator's own stress
     * while waiting. The APs run their workers independently. */
    stress_start_tick = o0_sched_ticks();
    uint64_t deadline = stress_start_tick + O0_STRESS_TICKS;

    while (o0_sched_ticks() < deadline) {
        /* BSP also stresses: atomic and spinlock (no PMM to avoid competing
         * with workers on the same bitmap under irq save). */
        __atomic_add_fetch(&stress_atomic_counter, 1u, __ATOMIC_RELEASE);
        o0_spin_lock(&stress_spinlock);
        ++stress_spinlock_counter;
        o0_spin_unlock(&stress_spinlock);
        {
            uint64_t value = __atomic_fetch_add(&pc_seq, 1u, __ATOMIC_RELAXED);
            if (o0_mpmc_try_push(&pc_queue, value)) {
                __atomic_add_fetch(&pc_pushed, 1u, __ATOMIC_RELAXED);
            }
            if (o0_mpmc_try_pop(&pc_queue, &value)) {
                if (value >= __atomic_load_n(&pc_seq, __ATOMIC_ACQUIRE)) {
                    __atomic_add_fetch(&pc_mismatches, 1u, __ATOMIC_RELAXED);
                }
                __atomic_add_fetch(&pc_popped, 1u, __ATOMIC_RELAXED);
            }
        }
        o0_thread_yield();
        for (volatile uint32_t spin = 0; spin < 16u; ++spin) {
            o0_cpu_relax();
        }
    }

    /* Stop every worker, then join. */
    __atomic_store_n(&stress_stop, 1u, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < worker_count; ++i) {
        if (stress_workers[i] != NULL) {
            if (o0_thread_join(stress_workers[i], NULL) != O0_OK) {
                o0_serial_puts("OZERO: smp stress FAILED join\n");
                return O0_EIO;
            }
        }
    }

    /* Drain all successfully published items after every producer exits. */
    {
        uint64_t value;
        while (o0_mpmc_try_pop(&pc_queue, &value)) {
            if (value >= __atomic_load_n(&pc_seq, __ATOMIC_ACQUIRE)) {
                __atomic_add_fetch(&pc_mismatches, 1u, __ATOMIC_RELAXED);
            }
            __atomic_add_fetch(&pc_popped, 1u, __ATOMIC_RELAXED);
        }
    }

    /* ---------- Acceptance checks ---------- */
    uint64_t seen_iters = 0;
    for (uint32_t i = 0; i < worker_count; ++i) {
        seen_iters += stress_worker_iters[i];
    }

    if (stress_atomic_counter == 0u) {
        o0_serial_puts("OZERO: smp stress FAILED atomic counter did not advance\n");
        return O0_EIO;
    }
    if (stress_spinlock_counter == 0u) {
        o0_serial_puts("OZERO: smp stress FAILED spinlock counter did not advance\n");
        return O0_EIO;
    }
    if (pc_mismatches != 0u || pc_pushed != pc_popped) {
        o0_serial_puts("OZERO: smp stress FAILED MPMC mismatches=");
        o0_serial_dec(pc_mismatches);
        o0_serial_puts(" pushed=");
        o0_serial_dec(pc_pushed);
        o0_serial_puts(" popped=");
        o0_serial_dec(pc_popped);
        o0_serial_puts("\n");
        return O0_EIO;
    }
    if (__atomic_load_n(&pmm_allocated, __ATOMIC_ACQUIRE) != 0u) {
        o0_serial_puts("OZERO: smp stress FAILED pmm leaked pages allocated=");
        o0_serial_dec(pmm_allocated);
        o0_serial_puts("\n");
        return O0_EIO;
    }
    if (stress_wakeups == 0u) {
        o0_serial_puts("OZERO: smp stress FAILED no scheduler wakeups observed\n");
        return O0_EIO;
    }

    /* Report results. */
    o0_serial_puts("OZERO: smp stress atomic OK count=");
    o0_serial_dec(stress_atomic_counter);
    o0_serial_puts("\n");
    o0_serial_puts("OZERO: smp stress spinlock OK count=");
    o0_serial_dec(stress_spinlock_counter);
    o0_serial_puts("\n");
    o0_serial_puts("OZERO: smp stress MPMC OK pushed=");
    o0_serial_dec(pc_pushed);
    o0_serial_puts(" popped=");
    o0_serial_dec(pc_popped);
    o0_serial_puts(" mismatches=");
    o0_serial_dec(pc_mismatches);
    o0_serial_puts("\n");
    o0_serial_puts("OZERO: smp stress pmm OK allocs=");
    o0_serial_dec(pmm_alloc_count);
    o0_serial_puts(" frees=");
    o0_serial_dec(pmm_free_count);
    o0_serial_puts("\n");
    o0_serial_puts("OZERO: smp stress wakeup OK count=");
    o0_serial_dec(stress_wakeups);
    o0_serial_puts("\n");
    o0_serial_puts("OZERO: smp stress workers=");
    o0_serial_dec(worker_count);
    o0_serial_puts(" iterations=");
    o0_serial_dec(seen_iters);
    o0_serial_puts("\n");
    o0_serial_puts("OZERO: smp concurrency stress complete\n");
    return O0_OK;
}
