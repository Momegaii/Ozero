/* Ozero kernel - interrupt dispatch and IRQ routing.
 *
 * Stage 3 routes the 16 legacy PIC lines only. Vector allocation is generic so
 * MSI/MSI-X and per-CPU vectors can be added without changing callers.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ozero/cpu.h"
#include "ozero/cpu_local.h"
#include "ozero/ioapic.h"
#include "ozero/irq.h"
#include "ozero/lapic.h"
#include "ozero/status.h"
#include "ozero/types.h"

#include "serial.h"
#include "thread_internal.h"

#define O0_IRQ_LINES 16u
#define O0_VECTOR_FIRST 32u
#define O0_VECTOR_COUNT 208u /* 32..239 */
#define O0_VECTOR_DEVICE_FIRST (O0_VECTOR_FIRST + O0_IRQ_LINES) /* 48 */

struct o0_irq_slot {
    o0_irq_handler_t handler;
    void *ctx;
    uint32_t flags;
    bool in_use;
};

/* MSI/MSI-X vectors have no I/O APIC line, so they get their own table. */
struct o0_vector_slot {
    o0_irq_handler_t handler;
    void *ctx;
    uint64_t count;
    bool in_use;
};

static struct o0_irq_slot irq_table[O0_IRQ_LINES];
static uint64_t irq_counts[O0_IRQ_LINES];
static struct o0_vector_slot vector_table[O0_VECTOR_COUNT];
static uint8_t vector_bitmap[O0_VECTOR_COUNT / 8u];
static bool dispatch_ready;

/* Per-CPU delivery accounting. The counter is incremented by the CPU that
 * receives the interrupt, before the handler runs, so it records delivery and
 * not handler behaviour. `timer` must equal the scheduler's own tick count on
 * every CPU; that equality is the delivery check in cpu_verify.c. */
enum o0_irq_class {
    O0_IRQ_CLASS_TIMER = 0,
    O0_IRQ_CLASS_IPI = 1,
    O0_IRQ_CLASS_DEVICE = 2,
    O0_IRQ_CLASS_UNEXPECTED = 3,
    O0_IRQ_CLASS_COUNT = 4
};

static uint64_t irq_class_counts[O0_MAX_CPUS][O0_IRQ_CLASS_COUNT];

static void account_irq(uint32_t cls) {
    uint32_t cpu = o0_cpu_index();
    if (cpu < O0_MAX_CPUS && cls < O0_IRQ_CLASS_COUNT) {
        __atomic_add_fetch(&irq_class_counts[cpu][cls], 1u, __ATOMIC_RELAXED);
    }
}

void o0_irq_account_timer(void) { account_irq(O0_IRQ_CLASS_TIMER); }
void o0_irq_account_ipi(void) { account_irq(O0_IRQ_CLASS_IPI); }
void o0_irq_account_device(void) { account_irq(O0_IRQ_CLASS_DEVICE); }
void o0_irq_account_unexpected(void) { account_irq(O0_IRQ_CLASS_UNEXPECTED); }

bool o0_irq_cpu_stats(uint32_t cpu, struct o0_irq_cpu_stats *out) {
    if (cpu >= O0_MAX_CPUS || out == NULL) {
        return false;
    }
    out->timer = __atomic_load_n(&irq_class_counts[cpu][O0_IRQ_CLASS_TIMER],
                                 __ATOMIC_ACQUIRE);
    out->ipi = __atomic_load_n(&irq_class_counts[cpu][O0_IRQ_CLASS_IPI],
                               __ATOMIC_ACQUIRE);
    out->device = __atomic_load_n(&irq_class_counts[cpu][O0_IRQ_CLASS_DEVICE],
                                  __ATOMIC_ACQUIRE);
    out->unexpected =
        __atomic_load_n(&irq_class_counts[cpu][O0_IRQ_CLASS_UNEXPECTED],
                        __ATOMIC_ACQUIRE);
    out->total = out->timer + out->ipi + out->device + out->unexpected;
    return true;
}

void o0_irq_report(void) {
    for (uint32_t cpu = 0u; cpu < O0_MAX_CPUS; ++cpu) {
        if (__atomic_load_n(&o0_cpu_local[cpu].online, __ATOMIC_ACQUIRE) == 0 &&
            cpu != 0u) {
            continue;
        }
        struct o0_irq_cpu_stats stats;
        if (!o0_irq_cpu_stats(cpu, &stats)) {
            continue;
        }
        o0_serial_puts("OZERO: irq cpu=");
        o0_serial_dec(cpu);
        o0_serial_puts(" total=");
        o0_serial_dec(stats.total);
        o0_serial_puts(" timer=");
        o0_serial_dec(stats.timer);
        o0_serial_puts(" ipi=");
        o0_serial_dec(stats.ipi);
        o0_serial_puts(" device=");
        o0_serial_dec(stats.device);
        o0_serial_puts(" unexpected=");
        o0_serial_dec(stats.unexpected);
        o0_serial_puts("\n");
    }
}

extern bool o0_pic_available(void);
extern o0_status o0_pic_mask(uint32_t line);
extern o0_status o0_pic_unmask(uint32_t line);
extern void o0_pic_eoi(uint32_t line);

struct x86_64_interrupt_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code, rip, cs, rflags;
};


void o0_irq_dispatch_init(void) {
    for (size_t i = 0; i < O0_IRQ_LINES; ++i) {
        irq_table[i].handler = NULL;
        irq_table[i].ctx = NULL;
        irq_table[i].flags = 0;
        irq_table[i].in_use = false;
        irq_counts[i] = 0;
    }
    for (size_t i = 0; i < sizeof(vector_bitmap); ++i) {
        vector_bitmap[i] = 0;
    }
    /* The 16 legacy line vectors stay with the I/O APIC/PIC path. */
    for (uint32_t v = 0; v < O0_IRQ_LINES; ++v) {
        vector_bitmap[v / 8u] |= (uint8_t)(1u << (v % 8u));
    }
    /* Vectors 0x40 (IPI) and 0x41 (LAPIC timer) have dedicated stubs and must
     * never be handed to a device through the generic allocator. */
    vector_bitmap[(0x40u - O0_VECTOR_FIRST) / 8u] |=
        (uint8_t)(1u << ((0x40u - O0_VECTOR_FIRST) % 8u));
    vector_bitmap[(0x41u - O0_VECTOR_FIRST) / 8u] |=
        (uint8_t)(1u << ((0x41u - O0_VECTOR_FIRST) % 8u));
    for (size_t i = 0; i < O0_VECTOR_COUNT; ++i) {
        vector_table[i].handler = NULL;
        vector_table[i].ctx = NULL;
        vector_table[i].count = 0;
        vector_table[i].in_use = false;
    }
    dispatch_ready = true;
}

/* Called from the assembly IRQ trampoline with interrupts disabled. */
void x86_irq_dispatch(struct x86_64_interrupt_frame *frame) {
    if (frame == NULL) {
        return;
    }
    uint64_t vector = frame->vector;

    /* Device vectors delivered by MSI/MSI-X: no I/O APIC line, so no PIC/IOAPIC
     * acknowledge step, just the local APIC EOI. */
    if (vector >= O0_VECTOR_DEVICE_FIRST &&
        vector < O0_VECTOR_FIRST + O0_VECTOR_COUNT) {
        o0_irq_account_device();
        if (o0_lapic_available()) {
            o0_lapic_eoi();
        }
        struct o0_vector_slot *vslot = &vector_table[vector - O0_VECTOR_FIRST];
        ++vslot->count;
        if (vslot->in_use && vslot->handler != NULL) {
            (void)vslot->handler(O0_GSI_NONE, vslot->ctx);
        }
        return;
    }

    if (vector < O0_VECTOR_FIRST || vector >= O0_VECTOR_FIRST + O0_IRQ_LINES) {
        o0_irq_account_unexpected();
        if (dispatch_ready) {
            o0_serial_puts("OZERO: unexpected interrupt vector=");
            o0_serial_dec(vector);
            o0_serial_puts("\n");
        }
        return;
    }

    uint32_t line = (uint32_t)(vector - O0_VECTOR_FIRST);
    ++irq_counts[line];
    if (line == 0u) {
        o0_irq_account_timer();
    } else {
        o0_irq_account_device();
    }

    /* Acknowledge the controller before the handler runs so a slow handler
     * cannot lose the next interrupt. Spurious IRQ7/IRQ15 are not detected
     * yet; they are counted like any other line. */
    if (o0_ioapic_available()) {
        o0_lapic_eoi();
    } else {
        o0_pic_eoi(line);
    }

    struct o0_irq_slot *slot = &irq_table[line];
    if (slot->in_use && slot->handler != NULL) {
        (void)slot->handler(line, slot->ctx);
    }

    if (line == 0) {
        o0_sched_tick();
    }
}

o0_status o0_irq_register(o0_gsi_t gsi, uint32_t flags, o0_irq_handler_t handler,
                          void *ctx) {
    if (handler == NULL) {
        return O0_EINVAL;
    }
    if (gsi >= O0_IRQ_LINES) {
        return O0_ENOSYS;
    }
    if (irq_table[gsi].in_use) {
        return O0_EBUSY;
    }
    irq_table[gsi].handler = handler;
    irq_table[gsi].ctx = ctx;
    irq_table[gsi].flags = flags;
    irq_table[gsi].in_use = true;
    if (o0_ioapic_available()) {
        (void)o0_pic_mask(gsi);
        return o0_ioapic_route_isa(gsi, O0_VECTOR_FIRST + gsi, flags, false);
    }
    return o0_pic_unmask(gsi);
}

o0_status o0_irq_unregister(o0_gsi_t gsi, o0_irq_handler_t handler, void *ctx) {
    if (gsi >= O0_IRQ_LINES) {
        return O0_ENOSYS;
    }
    if (!irq_table[gsi].in_use || irq_table[gsi].handler != handler ||
        irq_table[gsi].ctx != ctx) {
        return O0_ENOENT;
    }
    irq_table[gsi].handler = NULL;
    irq_table[gsi].ctx = NULL;
    irq_table[gsi].in_use = false;
    if (o0_ioapic_available()) {
        return o0_ioapic_set_mask(gsi, true);
    }
    return o0_pic_mask(gsi);
}

o0_status o0_irq_mask(o0_gsi_t gsi) {
    if (gsi >= O0_IRQ_LINES) {
        return O0_ENOSYS;
    }
    if (o0_ioapic_available()) {
        return o0_ioapic_set_mask(gsi, true);
    }
    if (!o0_pic_available()) {
        return O0_ENOSYS;
    }
    return o0_pic_mask(gsi);
}

o0_status o0_irq_unmask(o0_gsi_t gsi) {
    if (gsi >= O0_IRQ_LINES) {
        return O0_ENOSYS;
    }
    if (o0_ioapic_available()) {
        if (o0_ioapic_set_mask(gsi, false) != O0_OK) {
            return o0_ioapic_route_isa(gsi, O0_VECTOR_FIRST + gsi, 0, false);
        }
        return O0_OK;
    }
    if (!o0_pic_available()) {
        return O0_ENOSYS;
    }
    return o0_pic_unmask(gsi);
}

uint64_t o0_irq_count(o0_gsi_t gsi) {
    return gsi < O0_IRQ_LINES ? irq_counts[gsi] : 0;
}

O0_NODISCARD o0_status o0_irq_alloc_vectors(uint32_t count, o0_vector_t *out_first) {
    if (out_first == NULL || count == 0 || count > O0_VECTOR_COUNT) {
        return O0_EINVAL;
    }

    for (uint32_t start = 0; start + count <= O0_VECTOR_COUNT; ++start) {
        bool free = true;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t bit = start + i;
            if ((vector_bitmap[bit / 8u] & (uint8_t)(1u << (bit % 8u))) != 0) {
                free = false;
                break;
            }
        }
        if (!free) {
            continue;
        }
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t bit = start + i;
            vector_bitmap[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
        }
        *out_first = O0_VECTOR_FIRST + start;
        return O0_OK;
    }
    return O0_ENOMEM;
}

void o0_irq_free_vectors(o0_vector_t first, uint32_t count) {
    if (first < O0_VECTOR_FIRST || count > O0_VECTOR_COUNT) {
        return;
    }
    uint32_t start = first - O0_VECTOR_FIRST;
    if (start + count > O0_VECTOR_COUNT) {
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t bit = start + i;
        vector_bitmap[bit / 8u] &= (uint8_t)~(1u << (bit % 8u));
    }
}

O0_NODISCARD o0_status o0_irq_register_vector(o0_vector_t vector,
                                              o0_irq_handler_t handler, void *ctx) {
    if (handler == NULL) {
        return O0_EINVAL;
    }
    if (vector < O0_VECTOR_DEVICE_FIRST ||
        vector >= O0_VECTOR_FIRST + O0_VECTOR_COUNT) {
        return O0_EINVAL;
    }
    uint32_t bit = vector - O0_VECTOR_FIRST;
    if ((vector_bitmap[bit / 8u] & (uint8_t)(1u << (bit % 8u))) == 0u) {
        return O0_EPERM; /* not reserved through o0_irq_alloc_vectors */
    }
    struct o0_vector_slot *slot = &vector_table[bit];
    if (slot->in_use) {
        return O0_EBUSY;
    }
    slot->handler = handler;
    slot->ctx = ctx;
    slot->in_use = true;
    return O0_OK;
}

o0_status o0_irq_unregister_vector(o0_vector_t vector,
                                   o0_irq_handler_t handler, void *ctx) {
    if (vector < O0_VECTOR_DEVICE_FIRST ||
        vector >= O0_VECTOR_FIRST + O0_VECTOR_COUNT) {
        return O0_EINVAL;
    }
    struct o0_vector_slot *slot = &vector_table[vector - O0_VECTOR_FIRST];
    if (!slot->in_use || slot->handler != handler || slot->ctx != ctx) {
        return O0_ENOENT;
    }
    slot->handler = NULL;
    slot->ctx = NULL;
    slot->in_use = false;
    return O0_OK;
}

uint64_t o0_irq_vector_count(o0_vector_t vector) {
    if (vector < O0_VECTOR_FIRST || vector >= O0_VECTOR_FIRST + O0_VECTOR_COUNT) {
        return 0;
    }
    return vector_table[vector - O0_VECTOR_FIRST].count;
}

o0_irq_state_t o0_irq_save(void) {
    o0_irq_state_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

void o0_irq_restore(o0_irq_state_t state) {
    if ((state & (1ul << 9)) != 0) {
        __asm__ volatile ("sti" : : : "memory");
    }
}

bool o0_irq_enabled(void) {
    o0_irq_state_t flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    return (flags & (1ul << 9)) != 0;
}
