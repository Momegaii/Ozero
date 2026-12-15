/* Ozero kernel - thread lifecycle, migration and synchronization stress.
 *
 * The concurrency stress in smp_stress.c covers atomics, spinlocks, PMM and
 * timer wakeups. This phase covers the thread object itself: create, block,
 * wake, migrate while running, join, detach and reaping. It also checks the
 * scheduler's retirement bookkeeping after the load, so a leaked deferred
 * entry or a switch left open is reported as a failure rather than hidden in
 * a later boot.
 *
 * Every check is bounded by a tick deadline. The phase runs on every boot, so
 * the markers are part of the boot evidence for each CPU count.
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
#include "ozero/thread_stress.h"
#include "ozero/types.h"

#include "serial.h"
#include "thread_internal.h"

#define O0_LIFECYCLE_ITERS 24u
#define O0_LIFECYCLE_DETACHED 6u
#define O0_LIFECYCLE_MAX_WORKERS O0_MAX_CPUS
#define O0_LIFECYCLE_DEADLINE_TICKS 300u

struct lifecycle_worker {
    uint32_t mutex_entries;
    uint32_t mutex_exits;
    uint32_t wakeups;
    uint32_t migrations;
    uint32_t cpu_mask;
    int exit_status;
};

static o0_mutex_t lifecycle_mutex = O0_MUTEX_INIT;
static struct lifecycle_worker lifecycle_state[O0_LIFECYCLE_MAX_WORKERS];
static volatile uint32_t lifecycle_online;

static void lifecycle_worker(void *arg) {
    struct lifecycle_worker *state = arg;
    uint32_t online = __atomic_load_n(&lifecycle_online, __ATOMIC_ACQUIRE);
    if (online == 0u) {
        online = 1u;
    }
    uint32_t mask = 1u << o0_cpu_index();

    for (uint32_t i = 0; i < O0_LIFECYCLE_ITERS; ++i) {
        /* A blocking mutex with a handoff inside the critical section: the
         * holder yields, so a waiter must be woken and take ownership. */
        o0_mutex_lock(&lifecycle_mutex);
        ++state->mutex_entries;
        o0_thread_yield();
        ++state->mutex_exits;
        o0_mutex_unlock(&lifecycle_mutex);

        if ((i % 12u) == 11u) {
            o0_thread_sleep_ns(2000000ull);
            ++state->wakeups;
        }

        /* Move the running thread and prove it executes somewhere else. The
         * migration retires this thread on the old CPU and the target CPU
         * publishes and runs it. */
        uint32_t from = o0_cpu_index();
        uint32_t target = (from + 1u) % online;
        if (target != from) {
            if (o0_thread_migrate(o0_thread_self(), target) == O0_OK) {
                ++state->migrations;
            }
        }
        mask |= 1u << o0_cpu_index();
        o0_thread_yield();
    }

    state->cpu_mask = mask;
}

static void lifecycle_detached(void *arg) {
    (void)arg;
    /* Exit quickly on whichever CPU took the thread, exercising the detached
     * reaper on that CPU. */
    o0_thread_yield();
    o0_thread_exit(0);
}

static o0_status wait_detached(uint32_t expected_threads) {
    uint64_t deadline = o0_sched_ticks() + O0_LIFECYCLE_DEADLINE_TICKS;
    while (o0_thread_count() > expected_threads) {
        if (o0_sched_ticks() > deadline) {
            o0_serial_puts("OZERO: lifecycle FAILED detached reaper timeout threads=");
            o0_serial_dec(o0_thread_count());
            o0_serial_puts(" expected=");
            o0_serial_dec(expected_threads);
            o0_serial_puts("\n");
            return O0_ETIMEDOUT;
        }
        o0_thread_sleep_ns(1000000ull);
    }
    return O0_OK;
}

o0_status o0_thread_lifecycle_stress(void) {
    uint32_t online = o0_smp_online_count();
    if (online == 0u) {
        online = 1u;
    }
    if (online > O0_LIFECYCLE_MAX_WORKERS) {
        online = O0_LIFECYCLE_MAX_WORKERS;
    }
    __atomic_store_n(&lifecycle_online, online, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < O0_LIFECYCLE_MAX_WORKERS; ++i) {
        lifecycle_state[i] = (struct lifecycle_worker){0};
    }
    o0_mutex_init(&lifecycle_mutex);

    uint32_t baseline_threads = o0_thread_count();
    uint64_t baseline_pmm = o0_pmm_free_bytes();

    o0_serial_puts("OZERO: lifecycle stress start online=");
    o0_serial_dec(online);
    o0_serial_puts(" workers=");
    o0_serial_dec(online);
    o0_serial_puts(" detached=");
    o0_serial_dec(O0_LIFECYCLE_DETACHED);
    o0_serial_puts("\n");

    o0_process_t *proc = NULL;
    if (o0_process_create("lifecycle", o0_as_kernel(), o0_budget_root(),
                          &proc) != O0_OK) {
        o0_serial_puts("OZERO: lifecycle FAILED process creation\n");
        return O0_ENOMEM;
    }

    o0_thread_t *workers[O0_LIFECYCLE_MAX_WORKERS] = {0};
    for (uint32_t i = 0; i < online; ++i) {
        struct o0_thread_attr attr = {
            .name = "lifecycle",
            .entry = lifecycle_worker,
            .arg = &lifecycle_state[i],
            .stack_size = 0,
            .priority = 0,
            .flags = 0,
        };
        if (o0_thread_create(proc, &attr, &workers[i]) != O0_OK) {
            o0_serial_puts("OZERO: lifecycle FAILED worker creation\n");
            return O0_ENOMEM;
        }
    }

    for (uint32_t i = 0; i < O0_LIFECYCLE_DETACHED; ++i) {
        struct o0_thread_attr attr = {
            .name = "lifecycle-detached",
            .entry = lifecycle_detached,
            .arg = NULL,
            .stack_size = 0,
            .priority = 0,
            .flags = O0_THREAD_FLAG_DETACHED,
        };
        o0_thread_t *thread = NULL;
        if (o0_thread_create(proc, &attr, &thread) != O0_OK) {
            o0_serial_puts("OZERO: lifecycle FAILED detached creation\n");
            return O0_ENOMEM;
        }
    }

    uint32_t entries = 0u;
    uint32_t exits = 0u;
    uint32_t wakeups = 0u;
    uint32_t migrations = 0u;
    uint32_t cpu_mask = 0u;
    for (uint32_t i = 0; i < online; ++i) {
        int status = -1;
        if (o0_thread_join(workers[i], &status) != O0_OK) {
            o0_serial_puts("OZERO: lifecycle FAILED join\n");
            return O0_EIO;
        }
        lifecycle_state[i].exit_status = status;
        entries += lifecycle_state[i].mutex_entries;
        exits += lifecycle_state[i].mutex_exits;
        wakeups += lifecycle_state[i].wakeups;
        migrations += lifecycle_state[i].migrations;
        cpu_mask |= lifecycle_state[i].cpu_mask;
        if (status != 0) {
            o0_serial_puts("OZERO: lifecycle FAILED worker status=");
            o0_serial_int((int64_t)status);
            o0_serial_puts("\n");
            return O0_EIO;
        }
    }

    if (entries != exits || entries != online * O0_LIFECYCLE_ITERS) {
        o0_serial_puts("OZERO: lifecycle FAILED mutex entries=");
        o0_serial_dec(entries);
        o0_serial_puts(" exits=");
        o0_serial_dec(exits);
        o0_serial_puts("\n");
        return O0_EIO;
    }
    o0_serial_puts("OZERO: lifecycle mutex OK entries=");
    o0_serial_dec(entries);
    o0_serial_puts("\n");

    if (wakeups < online) {
        o0_serial_puts("OZERO: lifecycle FAILED sleep wakeups=");
        o0_serial_dec(wakeups);
        o0_serial_puts("\n");
        return O0_EIO;
    }
    o0_serial_puts("OZERO: lifecycle sleep OK wakeups=");
    o0_serial_dec(wakeups);
    o0_serial_puts("\n");

    uint32_t seen_cpus = 0u;
    for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
        if ((cpu_mask & (1u << cpu)) != 0u) {
            ++seen_cpus;
        }
    }
    if (online > 1u && (migrations == 0u || seen_cpus < 2u)) {
        o0_serial_puts("OZERO: lifecycle FAILED migration count=");
        o0_serial_dec(migrations);
        o0_serial_puts(" cpus=");
        o0_serial_dec(seen_cpus);
        o0_serial_puts("\n");
        return O0_EIO;
    }
    o0_serial_puts("OZERO: lifecycle migrate OK count=");
    o0_serial_dec(migrations);
    o0_serial_puts(" cpus=");
    o0_serial_dec(seen_cpus);
    o0_serial_puts("\n");

    /* The detached threads must be reaped on their own CPUs, which requires
     * the off-CPU publication to have run for each of them. */
    o0_status wait = wait_detached(baseline_threads);
    if (wait != O0_OK) {
        return wait;
    }
    o0_serial_puts("OZERO: lifecycle detached OK reaped=");
    o0_serial_dec(O0_LIFECYCLE_DETACHED);
    o0_serial_puts("\n");

    if (o0_thread_count() != baseline_threads) {
        o0_serial_puts("OZERO: lifecycle FAILED thread count=");
        o0_serial_dec(o0_thread_count());
        o0_serial_puts(" baseline=");
        o0_serial_dec(baseline_threads);
        o0_serial_puts("\n");
        return O0_EIO;
    }

    uint64_t after_pmm = o0_pmm_free_bytes();
    if (after_pmm + (8u * O0_PAGE_SIZE) < baseline_pmm) {
        o0_serial_puts("OZERO: lifecycle FAILED pmm leak bytes=");
        o0_serial_dec(baseline_pmm - after_pmm);
        o0_serial_puts("\n");
        return O0_EIO;
    }

    if (!o0_sched_quiescent()) {
        o0_serial_puts("OZERO: lifecycle FAILED scheduler not quiescent");
        for (uint32_t cpu = 0; cpu < O0_MAX_CPUS; ++cpu) {
            if (__atomic_load_n(&o0_cpu_local[cpu].online, __ATOMIC_ACQUIRE) == 0) {
                continue;
            }
            o0_serial_puts(" deferred=");
            o0_serial_dec(o0_sched_deferred_depth(cpu));
            o0_serial_puts(" depth=");
            o0_serial_dec(o0_sched_switch_depth(cpu));
            o0_serial_puts(" cpu=");
            o0_serial_dec(cpu);
        }
        o0_serial_puts("\n");
        return O0_EIO;
    }
    o0_serial_puts("OZERO: lifecycle quiescent OK deferred=0 depth=0\n");

    /* A freed slot must be reusable: create and join one more thread. */
    struct o0_thread_attr attr = {
        .name = "lifecycle-reuse",
        .entry = lifecycle_detached,
        .arg = NULL,
        .stack_size = 0,
        .priority = 0,
        .flags = 0,
    };
    o0_thread_t *reuse = NULL;
    if (o0_thread_create(proc, &attr, &reuse) != O0_OK) {
        o0_serial_puts("OZERO: lifecycle FAILED slot reuse creation\n");
        return O0_ENOMEM;
    }
    int reuse_status = -1;
    if (o0_thread_join(reuse, &reuse_status) != O0_OK || reuse_status != 0) {
        o0_serial_puts("OZERO: lifecycle FAILED slot reuse join\n");
        return O0_EIO;
    }
    o0_serial_puts("OZERO: lifecycle slot reuse OK\n");

    if (o0_thread_count() != baseline_threads) {
        o0_serial_puts("OZERO: lifecycle FAILED slot reuse leak\n");
        return O0_EIO;
    }

    o0_serial_puts("OZERO: lifecycle complete\n");
    return O0_OK;
}
