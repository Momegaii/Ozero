/* Ozero kernel - repeatable CPU benchmark suite. */
#ifndef O0_CPU_BENCH_H
#define O0_CPU_BENCH_H

#include "ozero/status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Runs every time-bounded workload and prints one `OZERO: bench ...` line per
 * workload. Must be called with the scheduler running. */
o0_status o0_cpu_bench_run(void);

#ifdef __cplusplus
}
#endif

#endif /* O0_CPU_BENCH_H */
