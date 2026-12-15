/* Host benchmark payload for the Ozero comparison.
 *
 * Runs the same workload set as the Ozero kernel benchmark with the same
 * time budget (20 ms per workload) and prints the same line format, so
 * tools/cpu-bench.py --parse can turn a set of runs into the same JSON shape
 * as the Ozero results. Build and run:
 *
 *   cc -O2 -pthread -o build/host-bench tools/bench/host-bench.c
 *   for i in $(seq 5); do ./build/host-bench; done > build/host.log
 *   python3 tools/cpu-bench.py --parse build/host.log --target linux \
 *       --out docs/comparison/results/linux-host.json
 *
 * The kernel runs this with one thread per online CPU; here the two-thread
 * workloads are pinned to one CPU so the comparison is per-core.
 *
 * Caveat: this is a userspace program on a general-purpose OS. `pmm` measures
 * mmap/munmap, not a page allocator, and `ipi` uses membarrier, the closest
 * userspace analogue of a TLB shootdown. Numbers are comparable in order of
 * magnitude, not instruction for instruction.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define BUDGET_NS 20000000ull
#define INNER 1024u
#define MEM_BYTES (64u * 1024u)

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void report(const char *name, const char *unit, uint64_t ops,
                   uint64_t ns) {
    uint64_t rate = ns == 0 ? 0 : ops * 1000000000ull / ns;
    printf("bench name=%s unit=%s ops=%llu ns=%llu ops_per_sec=%llu\n", name,
           unit, (unsigned long long)ops, (unsigned long long)ns,
           (unsigned long long)rate);
}

static volatile uint64_t sink;

static void bench_alu(void) {
    uint64_t start = now_ns();
    uint64_t ops = 0, x = 0x9e3779b97f4a7c15ull;
    do {
        for (uint32_t i = 0; i < INNER; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            x += 0x9e3779b97f4a7c15ull;
        }
        ops += INNER;
    } while (now_ns() - start < BUDGET_NS);
    sink ^= x;
    report("alu", "ops", ops, now_ns() - start);
}

static void bench_mul(void) {
    uint64_t start = now_ns();
    uint64_t ops = 0, x = 0x2545f4914f6cdd1dull;
    do {
        for (uint32_t i = 0; i < INNER; ++i) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            x ^= x >> 29;
        }
        ops += INNER;
    } while (now_ns() - start < BUDGET_NS);
    sink ^= x;
    report("mul", "ops", ops, now_ns() - start);
}

static unsigned char src[MEM_BYTES] __attribute__((aligned(64)));
static unsigned char dst[MEM_BYTES] __attribute__((aligned(64)));

static void bench_memcpy(void) {
    for (uint32_t i = 0; i < MEM_BYTES; ++i) {
        src[i] = (unsigned char)(i * 31u + 7u);
    }
    volatile unsigned char *out = dst;
    uint64_t start = now_ns(), bytes = 0;
    do {
        for (uint32_t i = 0; i < MEM_BYTES; ++i) {
            out[i] = src[i];
        }
        bytes += MEM_BYTES;
    } while (now_ns() - start < BUDGET_NS);
    sink ^= dst[0] + dst[MEM_BYTES - 1];
    report("memcpy", "bytes", bytes, now_ns() - start);
}

static void bench_memset(void) {
    volatile unsigned char *out = dst;
    uint64_t start = now_ns(), bytes = 0;
    unsigned char value = 0x5a;
    do {
        for (uint32_t i = 0; i < MEM_BYTES; ++i) {
            out[i] = value;
        }
        value = (unsigned char)(value + 1u);
        bytes += MEM_BYTES;
    } while (now_ns() - start < BUDGET_NS);
    sink ^= dst[0];
    report("memset", "bytes", bytes, now_ns() - start);
}

static void bench_pmm(void) {
    uint64_t start = now_ns(), ops = 0;
    do {
        void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page != MAP_FAILED) {
            *(volatile uint64_t *)page = 0xbeefcafeull;
            munmap(page, 4096);
            ++ops;
        }
    } while (now_ns() - start < BUDGET_NS);
    report("pmm", "ops", ops, now_ns() - start);
}

static void bench_mutex(void) {
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    uint64_t start = now_ns(), ops = 0;
    do {
        pthread_mutex_lock(&mutex);
        pthread_mutex_unlock(&mutex);
        ++ops;
    } while (now_ns() - start < BUDGET_NS);
    pthread_mutex_destroy(&mutex);
    report("mutex", "ops", ops, now_ns() - start);
}

static void bench_yield(void) {
    uint64_t start = now_ns(), ops = 0;
    do {
        sched_yield();
        ++ops;
    } while (now_ns() - start < BUDGET_NS);
    report("yield", "ops", ops, now_ns() - start);
}

static atomic_int partner_stop;

static void *partner_main(void *arg) {
    (void)arg;
    while (!atomic_load_explicit(&partner_stop, memory_order_acquire)) {
        sched_yield();
    }
    return NULL;
}

static void bench_ctx(void) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    sched_setaffinity(0, sizeof(set), &set);
    atomic_store(&partner_stop, 0);
    pthread_t partner;
    if (pthread_create(&partner, NULL, partner_main, NULL) != 0) {
        printf("bench name=ctx skipped=no_thread\n");
        return;
    }
    pthread_setaffinity_np(partner, sizeof(set), &set);
    usleep(1000);
    uint64_t start = now_ns(), ops = 0;
    do {
        sched_yield();
        ++ops;
    } while (now_ns() - start < BUDGET_NS);
    atomic_store_explicit(&partner_stop, 1, memory_order_release);
    pthread_join(partner, NULL);
    report("ctx", "ops", ops, now_ns() - start);
}

static void *noop_main(void *arg) {
    (void)arg;
    return NULL;
}

static void bench_thread(void) {
    uint64_t start = now_ns(), ops = 0;
    do {
        pthread_t thread;
        if (pthread_create(&thread, NULL, noop_main, NULL) != 0) {
            break;
        }
        pthread_join(thread, NULL);
        ++ops;
    } while (now_ns() - start < BUDGET_NS);
    report("thread", "ops", ops, now_ns() - start);
}

static void bench_ipi(void) {
#ifdef SYS_membarrier
    if (syscall(SYS_membarrier, 0 /* QUERY */, 0, 0) < 0) {
        printf("bench name=ipi skipped=no_membarrier\n");
        return;
    }
    if (syscall(SYS_membarrier, 3 /* REGISTER_PRIVATE_EXPEDITED */, 0, 0) < 0 &&
        errno != EBUSY) {
        printf("bench name=ipi skipped=no_membarrier\n");
        return;
    }
    uint64_t start = now_ns(), ops = 0;
    do {
        syscall(SYS_membarrier, 5 /* PRIVATE_EXPEDITED */, 0, 0);
        ++ops;
    } while (now_ns() - start < BUDGET_NS);
    report("ipi", "ops", ops, now_ns() - start);
#else
    printf("bench name=ipi skipped=no_membarrier\n");
#endif
}

static pthread_mutex_t wake_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake_cond = PTHREAD_COND_INITIALIZER;
static int wake_ready;
static uint64_t wake_start_ns;
static uint64_t wake_latency_ns;

static void *wake_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&wake_mutex);
    while (!wake_ready) {
        pthread_cond_wait(&wake_cond, &wake_mutex);
    }
    wake_latency_ns = now_ns() - wake_start_ns;
    pthread_mutex_unlock(&wake_mutex);
    return NULL;
}

static void bench_wakeup(void) {
    pthread_t thread;
    wake_ready = 0;
    if (pthread_create(&thread, NULL, wake_main, NULL) != 0) {
        printf("bench name=wakeup skipped=no_thread\n");
        return;
    }
    usleep(2000);
    wake_start_ns = now_ns();
    pthread_mutex_lock(&wake_mutex);
    wake_ready = 1;
    pthread_cond_signal(&wake_cond);
    pthread_mutex_unlock(&wake_mutex);
    pthread_join(thread, NULL);
    printf("bench name=wakeup unit=ns ops=1 ns=%llu ops_per_sec=%llu\n",
           (unsigned long long)wake_latency_ns,
           (unsigned long long)(wake_latency_ns == 0
                                    ? 0
                                    : 1000000000ull / wake_latency_ns));
}

int main(void) {
    printf("bench clock tsc_hz=1000000000 invariant=yes source=clock_gettime\n");
    bench_alu();
    bench_mul();
    bench_memcpy();
    bench_memset();
    bench_pmm();
    bench_mutex();
    bench_yield();
    bench_ctx();
    bench_thread();
    bench_ipi();
    bench_wakeup();
    printf("bench complete workloads=10\n");
    return 0;
}
