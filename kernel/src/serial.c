/* Ozero kernel - COM1 serial console.
 *
 * Polled 16550-compatible output on the first legacy serial port. No receive
 * path and no interrupt-driven transmit yet: early bring-up only needs a
 * reliable synchronous log.
 *
 * Output is collected one line per CPU and written to the port in one locked
 * burst when the newline arrives. The boot checks match whole marker lines, so
 * a line that two CPUs printed a piece at a time must never be interleaved.
 * A partial line is flushed when the buffer fills or when o0_serial_flush() is
 * called, for example before a halt.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "serial.h"

#define COM1 0x3f8
#define O0_SERIAL_CPU_MAX 4u
#define O0_SERIAL_LINE_MAX 256u

static inline void outb(uint16_t port, uint8_t value) {
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

static inline uint8_t inb(uint16_t port) {
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

/* Per-CPU line buffers and the single port lock. The lock is only held while
 * characters are written to the port, never while a line is being built. */
static char line_buf[O0_SERIAL_CPU_MAX][O0_SERIAL_LINE_MAX];
static uint32_t line_len[O0_SERIAL_CPU_MAX];
static volatile uint32_t tx_lock;

static bool serial_ready;

/* The CPU's own number, from the per-CPU block. Serial output starts before the
 * boot CPU installs that block, so a missing block means CPU 0. */
extern uint32_t o0_cpu_index(void);

static uint32_t serial_cpu(void) {
    uint32_t cpu = o0_cpu_index();
    return cpu < O0_SERIAL_CPU_MAX ? cpu : 0u;
}

static inline uint64_t irq_save_raw(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore_raw(uint64_t flags) {
    if ((flags & 0x200u) != 0u) {
        __asm__ volatile ("sti" : : : "memory");
    }
}

static void serial_wait_tx(void) {
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((inb(COM1 + 5) & 0x20) != 0) {
            return;
        }
    }
}

/* Write one character. The caller holds tx_lock. */
static void serial_write_char(char c) {
    if (c == '\n') {
        serial_wait_tx();
        outb(COM1, '\r');
    }
    serial_wait_tx();
    outb(COM1, (uint8_t)c);
}

/* Write this CPU's pending line as one burst. Interrupts stay off while the
 * port lock is held, so this CPU cannot re-enter the console while it owns it. */
static void serial_flush_cpu(uint32_t cpu) {
    uint32_t count = line_len[cpu];
    if (count == 0u) {
        return;
    }
    uint64_t flags = irq_save_raw();
    while (__atomic_exchange_n(&tx_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile ("pause");
    }
    for (uint32_t i = 0; i < count; ++i) {
        serial_write_char(line_buf[cpu][i]);
    }
    __atomic_store_n(&tx_lock, 0u, __ATOMIC_RELEASE);
    irq_restore_raw(flags);
    line_len[cpu] = 0;
}

void o0_serial_init(void) {
    outb(COM1 + 1, 0x00); /* disable interrupts */
    outb(COM1 + 3, 0x80); /* enable DLAB */
    outb(COM1 + 0, 0x01); /* divisor low: 115200 baud */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03); /* 8N1 */
    outb(COM1 + 2, 0xc7); /* FIFO enable, clear, 14-byte threshold */
    outb(COM1 + 4, 0x0b); /* DTR, RTS, OUT2 */
    serial_ready = true;
}

void o0_serial_putc(char c) {
    if (!serial_ready) {
        return;
    }
    uint32_t cpu = serial_cpu();
    if (line_len[cpu] >= O0_SERIAL_LINE_MAX) {
        serial_flush_cpu(cpu);
    }
    line_buf[cpu][line_len[cpu]++] = c;
    if (c == '\n') {
        serial_flush_cpu(cpu);
    }
}

void o0_serial_flush(void) {
    if (!serial_ready) {
        return;
    }
    serial_flush_cpu(serial_cpu());
}

void o0_serial_puts(const char *text) {
    if (text == NULL) {
        return;
    }
    while (*text != '\0') {
        o0_serial_putc(*text++);
    }
}

void o0_serial_hex(uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    o0_serial_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4) {
        o0_serial_putc(digits[(value >> (unsigned)shift) & 0xfU]);
    }
}

void o0_serial_dec(uint64_t value) {
    char buffer[21];
    size_t count = 0;
    do {
        buffer[count++] = (char)('0' + (value % 10U));
        value /= 10U;
    } while (value != 0 && count < sizeof(buffer));
    while (count > 0) {
        o0_serial_putc(buffer[--count]);
    }
}

void o0_serial_int(int64_t value) {
    if (value < 0) {
        o0_serial_putc('-');
        /* Avoid signed overflow for INT64_MIN. */
        o0_serial_dec((uint64_t)(-(value + 1)) + 1u);
    } else {
        o0_serial_dec((uint64_t)value);
    }
}

void o0_serial_dec32(uint32_t value) {
    o0_serial_dec((uint64_t)value);
}
