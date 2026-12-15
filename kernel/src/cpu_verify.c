/* Ozero kernel - CPU accounting, interrupt delivery and idle verification.
 *
 * Three checks, each independent of the code it verifies:
 *
 *   1. The scheduler counts one tick per timer interrupt. The interrupt layer
 *      counts deliveries on its own, so `timer` must equal `total_ticks` for
 *      every online CPU. A tick that came from anywhere else, or a lost timer
 *      interrupt, breaks the equality.
 *   2. Idle time is the time the idle thread was current, and an idle CPU must
 *      halt. A measured window on an otherwise idle CPU must show idle ticks,
 *      timer interrupts and at least one halt for the same period.
 *   3. No CPU may report an unexpected interrupt vector.
 *
 * The window is 20 scheduler ticks (200 ms at 100 Hz). It is skipped with an
 * explicit marker on a single-CPU boot, where no CPU is idle long enough.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ozero/cpu.h"
#include "ozero/cpu_local.h"
#include "ozero/cpu_verify.h"
#include "ozero/irq.h"
#include "ozero/status.h"
#include "ozero/thread.h"
#include "ozero/types.h"

#include "serial.h"
#include "thread_internal.h"

#define O0_IDLE_WINDOW_TICKS 20u
#define O0_IDLE_WINDOW_NS 200000000ull
#define O0_IDLE_MIN_TICKS 15u

static bool online_cpu(uint32_t cpu) {
    return __atomic_load_n(&o0_cpu_local[cpu].online, __ATOMIC_ACQUIRE) != 0;
}

o0_status o0_cpu_accounting_verify(void) {
    bool ok = true;

    for (uint32_t cpu = 0u; cpu < O0_MAX_CPUS; ++cpu) {
        if (!online_cpu(cpu)) {
            continue;
        }
        struct o0_cpu_usage usage;
        struct o0_irq_cpu_stats irq;
        if (!o0_sched_cpu_usage(cpu, &usage) || !o0_irq_cpu_stats(cpu, &irq)) {
            o0_serial_puts("OZERO: cpu accounting FAILED unreadable cpu=");
            o0_serial_dec(cpu);
            o0_serial_puts("\n");
            return O0_EIO;
        }

        o0_serial_puts("OZERO: cpu accounting cpu=");
        o0_serial_dec(cpu);
        o0_serial_puts(" ticks=");
        o0_serial_dec(usage.total_ticks);
        o0_serial_puts(" idle=");
        o0_serial_dec(usage.idle_ticks);
        o0_serial_puts(" busy=");
        o0_serial_dec(usage.busy_permille / 10u);
        o0_serial_puts("% timer_irqs=");
        o0_serial_dec(irq.timer);
        o0_serial_puts(" halts=");
        o0_serial_dec(o0_cpu_halt_count(cpu));
        o0_serial_puts(" ready=");
        o0_serial_dec(usage.ready);
        o0_serial_puts("\n");

        if (usage.idle_ticks > usage.total_ticks) {
            o0_serial_puts("OZERO: cpu accounting FAILED idle exceeds total cpu=");
            o0_serial_dec(cpu);
            o0_serial_puts("\n");
            ok = false;
        }
        uint32_t expected_busy =
            usage.total_ticks == 0u
                ? 0u
                : (uint32_t)(((usage.total_ticks - usage.idle_ticks) * 1000u) /
                             usage.total_ticks);
        if (expected_busy != usage.busy_permille) {
            o0_serial_puts("OZERO: cpu accounting FAILED busy share cpu=");
            o0_serial_dec(cpu);
            o0_serial_puts(" reported=");
            o0_serial_dec(usage.busy_permille);
            o0_serial_puts(" expected=");
            o0_serial_dec(expected_busy);
            o0_serial_puts("\n");
            ok = false;
        }
        if (irq.timer != usage.total_ticks) {
            o0_serial_puts("OZERO: cpu accounting FAILED timer mismatch cpu=");
            o0_serial_dec(cpu);
            o0_serial_puts(" scheduler_ticks=");
            o0_serial_dec(usage.total_ticks);
            o0_serial_puts(" delivered=");
            o0_serial_dec(irq.timer);
            o0_serial_puts("\n");
            ok = false;
        }
        if (irq.unexpected != 0u) {
            o0_serial_puts("OZERO: interrupt accounting FAILED unexpected cpu=");
            o0_serial_dec(cpu);
            o0_serial_puts(" count=");
            o0_serial_dec(irq.unexpected);
            o0_serial_puts("\n");
            ok = false;
        }
    }

    if (!ok) {
        return O0_EIO;
    }
    o0_serial_puts("OZERO: cpu accounting OK\n");
    o0_serial_puts("OZERO: interrupt accounting OK\n");

    /* Pick an application processor: it is the CPU with no work while this
     * thread sleeps on the boot processor. */
    uint32_t target = UINT32_MAX;
    for (uint32_t cpu = 1u; cpu < O0_MAX_CPUS; ++cpu) {
        if (online_cpu(cpu)) {
            target = cpu;
            break;
        }
    }
    if (target == UINT32_MAX) {
        o0_serial_puts("OZERO: idle efficiency skipped online=1\n");
        return O0_OK;
    }

    struct o0_cpu_usage before;
    struct o0_irq_cpu_stats irq_before;
    if (!o0_sched_cpu_usage(target, &before) ||
        !o0_irq_cpu_stats(target, &irq_before)) {
        return O0_EIO;
    }
    uint64_t halts_before = o0_cpu_halt_count(target);

    o0_thread_sleep_ns(O0_IDLE_WINDOW_NS);

    struct o0_cpu_usage after;
    struct o0_irq_cpu_stats irq_after;
    if (!o0_sched_cpu_usage(target, &after) ||
        !o0_irq_cpu_stats(target, &irq_after)) {
        return O0_EIO;
    }
    uint64_t halts_after = o0_cpu_halt_count(target);

    uint64_t tick_delta = after.total_ticks - before.total_ticks;
    uint64_t idle_delta = after.idle_ticks - before.idle_ticks;
    uint64_t timer_delta = irq_after.timer - irq_before.timer;
    uint64_t halt_delta = halts_after - halts_before;
    uint32_t busy = tick_delta == 0u
                        ? 0u
                        : (uint32_t)(((tick_delta - idle_delta) * 1000u) / tick_delta);

    o0_serial_puts("OZERO: idle efficiency cpu=");
    o0_serial_dec(target);
    o0_serial_puts(" window_ticks=");
    o0_serial_dec(tick_delta);
    o0_serial_puts(" idle_delta=");
    o0_serial_dec(idle_delta);
    o0_serial_puts(" timer_delta=");
    o0_serial_dec(timer_delta);
    o0_serial_puts(" halt_delta=");
    o0_serial_dec(halt_delta);
    o0_serial_puts(" busy=");
    o0_serial_dec(busy / 10u);
    o0_serial_puts("%\n");

    if (idle_delta < O0_IDLE_MIN_TICKS || timer_delta < O0_IDLE_MIN_TICKS) {
        o0_serial_puts("OZERO: idle efficiency FAILED idle_cpu_did_not_idle\n");
        return O0_EIO;
    }
    if (halt_delta == 0u) {
        o0_serial_puts("OZERO: idle efficiency FAILED idle_cpu_did_not_halt\n");
        return O0_EIO;
    }
    if (idle_delta > tick_delta) {
        o0_serial_puts("OZERO: idle efficiency FAILED idle_delta_exceeds_ticks\n");
        return O0_EIO;
    }
    o0_serial_puts("OZERO: idle efficiency OK\n");
    return O0_OK;
}
