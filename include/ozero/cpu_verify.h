/* Ozero kernel - CPU accounting, interrupt delivery and idle verification. */
#ifndef O0_CPU_VERIFY_H
#define O0_CPU_VERIFY_H

#include "ozero/status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Checks that per-CPU ticks equal delivered timer interrupts, that the busy
 * share is derived correctly, that no unexpected vector arrived, and that an
 * idle CPU accounts idle ticks and halts during a measured window. Returns
 * O0_OK only when every check passes. */
o0_status o0_cpu_accounting_verify(void);

#ifdef __cplusplus
}
#endif

#endif /* O0_CPU_VERIFY_H */
