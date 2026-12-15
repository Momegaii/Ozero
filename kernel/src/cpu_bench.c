/* Ozero kernel - repeatable CPU benchmark suite.
 *
 * Every workload is time-bounded, so a run reports throughput instead of a
 * fixed iteration count that means different things on different machines.
 * The measurement clock is the TSC, calibrated once against the scheduler tick
 * (the PIT-calibrated LAPIC timer, 100 Hz). The TSC is a measurement clock
 * only: scheduling, sleeps and timers stay on the LAPIC tick, so a CPU whose
 * TSC is not invariant changes the reported numbers but cannot change kernel
 * behaviour. Each line states the clock it used.
 *
 * Output is line-oriented and stable for tools/cpu-bench.py:
 *
 *   OZERO: bench clock tsc_hz=<n> invariant=<yes|no> source=<tsc>
 *   OZERO: bench name=<id> unit=<unit> ops=<n> ns=<n> ops_per_sec=<n>
 *   OZERO: bench name=ipi skipped=online1
 *   OZERO: bench verify=<hex>
 *   OZERO: bench complete workloads=<n>
 *
 * `verify` is the result of a fixed-size deterministic workload. It must match
 * across runs of the same build; a mismatch means the compiler removed work.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ozero/cpu.h"
#include "ozero/cpu_bench.h"
#include "ozero/cpu_local.h"
#include "ozero/mm.h"
#include "ozero/smp.h"
#include "ozero/status.h"
#include "ozero/sync.h"
#include "ozero/thread.h"
#include "ozero/types.h"

#include "serial.h"
#include "thread_internal.h"

#define O0_BENCH_BUDGET_MS 20u
#define O0_BENCH_CALIBRATION_TICKS 10u
#define O0_BENCH_MEM_BYTES (64u * 1024u)
#define O0_BENCH_INNER 1024u
#define O0_BENCH_VERIFY_ITERS 100000u

static uint64_t bench_tsc_hz;
static bool bench_invariant;
static volatile uint64_t bench_sink;

static uint8_t bench_src[O0_BENCH_MEM_BYTES] __attribute__((aligned(64)));
static uint8_t bench_dst[O0_BENCH_MEM_BYTES] __attribute__((aligned(64)));

static volatile uint32_t bench_partner_stop;
static volatile uint64_t bench_partner_yields;

static uint64_t bench_now(void) {
    return o0_rdtsc();
}

static uint64_t bench_ns(uint64_t cycles) {
    if (bench_tsc_hz == 0u) {
        return 0u;
    }
    return (cycles / bench_tsc_hz) * 1000000000ull +
           ((cycles % bench_tsc_hz) * 1000000000ull) / bench_tsc_hz;
}

static void bench_report(const char *name, const char *unit, uint64_t ops,
                         uint64_t cycles) {
    uint64_t ns = bench_ns(cycles);
    uint64_t per_sec = ns == 0u ? 0u : (ops * 1000000000ull) / ns;
    o0_serial_puts("OZERO: bench name=");
    o0_serial_puts(name);
    o0_serial_puts(" unit=");
    o0_serial_puts(unit);
    o0_serial_puts(" ops=");
    o0_serial_dec(ops);
    o0_serial_puts(" ns=");
    o0_serial_dec(ns);
    o0_serial_puts(" ops_per_sec=");
    o0_serial_dec(per_sec);
    o0_serial_puts("\n");
}

/* One calibration window of ten scheduler ticks. The TSC delta over that known
 * wall-clock interval gives cycles per second. */
static bool bench_calibrate(void) {
    uint64_t tick0 = o0_sched_ticks();
    uint64_t t0 = bench_now();
    uint64_t spin = 0u;
    while (o0_sched_ticks() - tick0 < O0_BENCH_CALIBRATION_TICKS) {
        if (++spin > 2000000000ull) {
            return false;
        }
        o0_cpu_relax();
    }
    uint64_t t1 = bench_now();
    uint64_t cycles = t1 - t0;
    if (cycles == 0u) {
        return false;
    }
    bench_tsc_hz = cycles * (uint64_t)o0_sched_hz() / O0_BENCH_CALIBRATION_TICKS;
    const struct o0_cpu_features *features = o0_cpu_features();
    bench_invariant = features != NULL && features->invariant_tsc;
    o0_serial_puts("OZERO: bench clock tsc_hz=");
    o0_serial_dec(bench_tsc_hz);
    o0_serial_puts(" invariant=");
    o0_serial_puts(bench_invariant ? "yes" : "no");
    o0_serial_puts(" source=tsc\n");
    return bench_tsc_hz != 0u;
}

static void bench_alu(void) {
    uint64_t start = bench_now();
    uint64_t ops = 0u;
    uint64_t x = 0x9e3779b97f4a7c15ull;
    do {
        for (uint32_t i = 0u; i < O0_BENCH_INNER; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            x += 0x9e3779b97f4a7c15ull;
        }
        ops += O0_BENCH_INNER;
    } while (bench_now() - start < (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS);
    bench_sink ^= x;
    bench_report("alu", "ops", ops, bench_now() - start);
}

static void bench_mul(void) {
    uint64_t start = bench_now();
    uint64_t ops = 0u;
    uint64_t x = 0x2545f4914f6cdd1dull;
    do {
        for (uint32_t i = 0u; i < O0_BENCH_INNER; ++i) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            x ^= x >> 29;
        }
        ops += O0_BENCH_INNER;
    } while (bench_now() - start < (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS);
    bench_sink ^= x;
    bench_report("mul", "ops", ops, bench_now() - start);
}

static void bench_memcpy(void) {
    for (uint32_t i = 0u; i < O0_BENCH_MEM_BYTES; ++i) {
        bench_src[i] = (uint8_t)(i * 31u + 7u);
    }
    volatile uint8_t *dst = bench_dst;
    const uint8_t *src = bench_src;
    uint64_t start = bench_now();
    uint64_t bytes = 0u;
    uint64_t budget = (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS;
    do {
        for (uint32_t i = 0u; i < O0_BENCH_MEM_BYTES; ++i) {
            dst[i] = src[i];
        }
        bytes += O0_BENCH_MEM_BYTES;
    } while (bench_now() - start < budget);
    bench_sink ^= bench_dst[0] + bench_dst[O0_BENCH_MEM_BYTES - 1u];
    bench_report("memcpy", "bytes", bytes, bench_now() - start);
}

static void bench_memset(void) {
    volatile uint8_t *dst = bench_dst;
    uint64_t start = bench_now();
    uint64_t bytes = 0u;
    uint64_t budget = (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS;
    uint8_t value = 0x5a;
    do {
        for (uint32_t i = 0u; i < O0_BENCH_MEM_BYTES; ++i) {
            dst[i] = value;
        }
        value = (uint8_t)(value + 1u);
        bytes += O0_BENCH_MEM_BYTES;
    } while (bench_now() - start < budget);
    bench_sink ^= bench_dst[0];
    bench_report("memset", "bytes", bytes, bench_now() - start);
}

static void bench_pmm(void) {
    uint64_t start = bench_now();
    uint64_t ops = 0u;
    uint64_t budget = (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS;
    do {
        o0_paddr_t page = o0_pmm_alloc_pages(0);
        if (page != 0u) {
            void *virt = o0_phys_to_virt(page);
            if (virt != NULL) {
                *(volatile uint64_t *)virt = 0xbeefcafeull;
            }
            o0_pmm_free_pages(page, 0);
            ++ops;
        }
    } while (bench_now() - start < budget);
    bench_report("pmm", "ops", ops, bench_now() - start);
}

static void bench_mutex(void) {
    o0_mutex_t mutex = O0_MUTEX_INIT;
    o0_mutex_init(&mutex);
    uint64_t start = bench_now();
    uint64_t ops = 0u;
    uint64_t budget = (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS;
    do {
        o0_mutex_lock(&mutex);
        o0_mutex_unlock(&mutex);
        ++ops;
    } while (bench_now() - start < budget);
    bench_report("mutex", "ops", ops, bench_now() - start);
}

static void bench_yield(void) {
    uint64_t start = bench_now();
    uint64_t ops = 0u;
    uint64_t budget = (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS;
    do {
        o0_thread_yield();
        ++ops;
    } while (bench_now() - start < budget);
    bench_report("yield", "ops", ops, bench_now() - start);
}

static void bench_partner(void *arg) {
    (void)arg;
    while (__atomic_load_n(&bench_partner_stop, __ATOMIC_ACQUIRE) == 0u) {
        o0_thread_yield();
        __atomic_add_fetch(&bench_partner_yields, 1u, __ATOMIC_RELAXED);
    }
}

static void bench_ctx(void) {
    __atomic_store_n(&bench_partner_stop, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&bench_partner_yields, 0u, __ATOMIC_RELEASE);
    struct o0_thread_attr attr = {
        .name = "bench-partner",
        .entry = bench_partner,
        .arg = NULL,
        .stack_size = 0,
        .priority = 0,
        .flags = 0,
    };
    o0_thread_t *partner = NULL;
    if (o0_thread_create(o0_process_current(), &attr, &partner) != O0_OK) {
        o0_serial_puts("OZERO: bench name=ctx skipped=no_thread\n");
        return;
    }
    /* Both sides of the ping-pong must share one CPU or the measurement is a
     * no-op: a lone thread's yield finds nothing to switch to. */
    uint32_t cpu = o0_cpu_index();
    if (o0_thread_migrate(partner, cpu) != O0_OK) {
        o0_serial_puts("OZERO: bench name=ctx note=partner_on_other_cpu\n");
    }
    o0_thread_sleep_ns(1000000ull);

    uint64_t switches_before = o0_sched_cpu_switch_count(cpu);
    uint64_t start = bench_now();
    uint64_t budget = (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS;
    uint64_t spins = 0u;
    do {
        o0_thread_yield();
        ++spins;
    } while (bench_now() - start < budget);
    uint64_t cycles = bench_now() - start;
    uint64_t switches = o0_sched_cpu_switch_count(cpu) - switches_before;

    __atomic_store_n(&bench_partner_stop, 1u, __ATOMIC_RELEASE);
    o0_thread_join(partner, NULL);
    bench_report("ctx", "switches", switches, cycles);
}

static void bench_noop(void *arg) {
    (void)arg;
}

static volatile uint64_t bench_wake_tsc_start;
static volatile uint64_t bench_wake_tsc_end;

static void bench_wake_target(void *arg) {
    (void)arg;
    __atomic_store_n(&bench_wake_tsc_end, bench_now(), __ATOMIC_RELEASE);
}

static void bench_thread(void) {
    uint64_t start = bench_now();
    uint64_t ops = 0u;
    uint64_t budget = (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS;
    do {
        struct o0_thread_attr attr = {
            .name = "bench-noop",
            .entry = bench_noop,
            .arg = NULL,
            .stack_size = 0,
            .priority = 0,
            .flags = 0,
        };
        o0_thread_t *thread = NULL;
        if (o0_thread_create(o0_process_current(), &attr, &thread) != O0_OK) {
            break;
        }
        /* Keep the new thread on this CPU: a cross-CPU wake would be measured
         * as tick latency, which the wakeup workload reports separately. */
        if (o0_thread_migrate(thread, o0_cpu_index()) != O0_OK) {
            o0_thread_join(thread, NULL);
            break;
        }
        o0_thread_join(thread, NULL);
        ++ops;
    } while (bench_now() - start < budget);
    bench_report("thread", "ops", ops, bench_now() - start);
}

static void bench_ipi(void) {
    if (o0_smp_online_count() <= 1u) {
        o0_serial_puts("OZERO: bench name=ipi skipped=online1\n");
        return;
    }
    uint64_t addr = (uint64_t)(uintptr_t)&bench_sink;
    uint64_t start = bench_now();
    uint64_t ops = 0u;
    uint64_t budget = (bench_tsc_hz / 1000u) * O0_BENCH_BUDGET_MS;
    do {
        if (o0_tlb_shootdown(addr) != O0_OK) {
            break;
        }
        ++ops;
    } while (bench_now() - start < budget);
    bench_report("ipi", "ops", ops, bench_now() - start);
}

/* Time from "another CPU is asked to run a thread" to "the thread runs". The
 * idle CPU halts between ticks, so this is bounded by the tick period unless a
 * wake IPI is implemented. Reported as a single latency, not a rate. */
static void bench_wakeup(void) {
    if (o0_smp_online_count() <= 1u) {
        o0_serial_puts("OZERO: bench name=wakeup skipped=online1\n");
        return;
    }
    struct o0_thread_attr attr = {
        .name = "bench-wake",
        .entry = bench_wake_target,
        .arg = NULL,
        .stack_size = 0,
        .priority = 0,
        .flags = 0,
    };
    __atomic_store_n(&bench_wake_tsc_end, 0u, __ATOMIC_RELEASE);
    o0_thread_t *thread = NULL;
    if (o0_thread_create(o0_process_current(), &attr, &thread) != O0_OK) {
        o0_serial_puts("OZERO: bench name=wakeup skipped=no_thread\n");
        return;
    }
    __atomic_store_n(&bench_wake_tsc_start, bench_now(), __ATOMIC_RELEASE);
    o0_thread_join(thread, NULL);
    uint64_t end = __atomic_load_n(&bench_wake_tsc_end, __ATOMIC_ACQUIRE);
    uint64_t start = __atomic_load_n(&bench_wake_tsc_start, __ATOMIC_ACQUIRE);
    if (end == 0u || end < start) {
        o0_serial_puts("OZERO: bench name=wakeup skipped=no_sample\n");
        return;
    }
    uint64_t ns = bench_ns(end - start);
    o0_serial_puts("OZERO: bench name=wakeup unit=ns ops=1 ns=");
    o0_serial_dec(ns);
    o0_serial_puts(" ops_per_sec=");
    o0_serial_dec(ns == 0u ? 0u : 1000000000ull / ns);
    o0_serial_puts("\n");
}

/* A fixed-size workload whose result must not change between runs of the same
 * build. It proves the timing loops above are not the only code that survived
 * optimisation. */
static uint64_t bench_verify(void) {
    uint64_t x = 0xcbf29ce484222325ull;
    for (uint32_t i = 0u; i < O0_BENCH_VERIFY_ITERS; ++i) {
        x ^= (uint64_t)i * 0x100000001b3ull;
        x = (x << 7) | (x >> 57);
        x += 0x9e3779b97f4a7c15ull;
    }
    return x;
}

o0_status o0_cpu_bench_run(void) {
    if (o0_sched_hz() == 0u) {
        return O0_EINVAL;
    }
    o0_serial_puts("OZERO: bench start\n");
    /* Measurement window: keep the balancer from moving the two-thread
     * workloads apart and changing what is being measured. */
    o0_sched_set_balancing(false);
    if (!bench_calibrate()) {
        o0_serial_puts("OZERO: bench clock FAILED\n");
        return O0_EIO;
    }

    uint32_t workloads = 0u;
    bench_alu();
    ++workloads;
    bench_mul();
    ++workloads;
    bench_memcpy();
    ++workloads;
    bench_memset();
    ++workloads;
    bench_pmm();
    ++workloads;
    bench_mutex();
    ++workloads;
    bench_yield();
    ++workloads;
    bench_ctx();
    ++workloads;
    bench_thread();
    ++workloads;
    bench_ipi();
    ++workloads;
    bench_wakeup();
    ++workloads;

    uint64_t verify = bench_verify();
    o0_serial_puts("OZERO: bench verify=");
    o0_serial_hex(verify);
    o0_serial_puts(" sink=");
    o0_serial_hex(bench_sink);
    o0_serial_puts("\n");
    o0_sched_set_balancing(true);
    o0_serial_puts("OZERO: bench complete workloads=");
    o0_serial_dec(workloads);
    o0_serial_puts("\n");
    return O0_OK;
}
