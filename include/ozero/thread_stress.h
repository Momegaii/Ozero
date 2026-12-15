/* Ozero kernel - thread lifecycle, migration and synchronization stress.
 *
 * Covers create, block, wake, migrate-while-running, join, detach and reaping,
 * then checks that the scheduler has published every retirement and that the
 * thread table and PMM are back at their baseline. Runs on every boot.
 */
#ifndef O0_THREAD_STRESS_H
#define O0_THREAD_STRESS_H

#include "ozero/status.h"

#ifdef __cplusplus
extern "C" {
#endif

o0_status o0_thread_lifecycle_stress(void);

#ifdef __cplusplus
}
#endif

#endif /* O0_THREAD_STRESS_H */
