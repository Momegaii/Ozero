/* Ozero kernel - SMP concurrency stress test.
 *
 * Exercises spinlocks, atomic operations, acquire/release ordering,
 * concurrent PMM allocation/free and scheduler wakeups across every online
 * CPU beyond the BSP. Runs under QEMU SMP (-smp 2/4) and reports serial
 * markers for CI acceptance. Weak-memory validation on physical hardware is
 * a separate milestone and is intentionally not covered here.
 */
#ifndef O0_SMP_STRESS_H
#define O0_SMP_STRESS_H

#include <stddef.h>
#include <stdint.h>

#include "ozero/status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Runs spinlock, atomic, producer-consumer, PMM and scheduler-wakeup stress
 * across every online CPU. Returns O0_OK when every stress dimension passes;
 * returns an error status (and panics on hard failures such as a timeout or
 * a leaked page) so a boot can be treated as failed. Only meaningful after
 * o0_smp_start() has brought APs online. */
o0_status o0_smp_concurrency_stress(void);

#ifdef __cplusplus
}
#endif

#endif /* O0_SMP_STRESS_H */
