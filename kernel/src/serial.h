/* Ozero kernel - COM1 serial console (internal interface). */
#ifndef O0_SERIAL_H
#define O0_SERIAL_H

#include <stdint.h>

void o0_serial_init(void);
void o0_serial_putc(char c);
void o0_serial_puts(const char *text);
void o0_serial_hex(uint64_t value);
void o0_serial_dec(uint64_t value);
void o0_serial_int(int64_t value);
void o0_serial_dec32(uint32_t value);

/* Write the pending partial line of this CPU now. Lines are written when their
 * newline arrives; call this before a halt so an unterminated line is not lost. */
void o0_serial_flush(void);

#endif /* O0_SERIAL_H */
