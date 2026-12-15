/* Ozero kernel - thread and process control blocks (internal).
 *
 * Kernel threads only in Stage 3: every thread runs in ring 0 on its own kernel
 * stack. User-mode entry, syscall and TLS programming belong to later stages and
 * are tracked in docs/decisions/0002-stage3-thread-model.md.
 */
#ifndef O0_THREAD_INTERNAL_H
#define O0_THREAD_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ozero/handle.h"
#include "ozero/mm.h"
#include "ozero/object.h"
#include "ozero/thread.h"
#include "ozero/types.h"

#define O0_MAX_THREADS 32u
#define O0_MAX_PROCESSES 8u
#define O0_THREAD_NAME_MAX 24u
#define O0_PROCESS_NAME_MAX 32u
#define O0_THREAD_STACK_PAGES 4u
#define O0_THREAD_PRIORITY_IDLE (-1000)

enum o0_thread_state {
    O0_THREAD_UNUSED = 0,
    O0_THREAD_READY = 1,
    O0_THREAD_RUNNING = 2,
    O0_THREAD_BLOCKED = 3,
    O0_THREAD_EXITED = 4
};

enum o0_thread_block_reason {
    O0_BLOCK_NONE = 0,
    O0_BLOCK_SLEEP = 1,
    O0_BLOCK_JOIN = 2,
    O0_BLOCK_MUTEX = 3,
    O0_BLOCK_IPC = 4
};

struct o0_thread {
    uint64_t rsp;                     /* saved stack pointer while not running */
    struct o0_thread *next_ready;     /* ready-queue link */
    struct o0_thread *wait_next;      /* wait-list link (mutexes) */
    struct o0_thread *join_waiter;    /* thread blocked in o0_thread_join */
    struct o0_process *proc;

    void (*entry)(void *arg);
    void *arg;

    o0_vaddr_t stack_base;
    size_t stack_size;
    o0_vaddr_t kstack_base;   /* mapped kernel stack; guard page below */
    size_t kstack_pages;
    uint64_t kernel_stack_top; /* TSS.RSP0 for this thread */
    bool user;
    bool detached;
    uint64_t user_entry;
    uint64_t user_rsp;
    uint64_t user_arg0;
    uint64_t user_arg1;
    uint64_t user_arg2;
    int64_t wake_status;
    /* Wake handshake. O0_WAKE_PENDING records a wake that arrived before the
     * thread was in a state that could accept it; O0_WAKE_OFFPUB is set once
     * the thread has actually left its stack, after which a waker may queue it
     * directly. Both are updated with atomics, never with a plain store: a
     * waker on another CPU can run at any point. */
    uint32_t wake_state;

    uint64_t wake_tick;
    int exit_status;

    uint32_t id;
    uint32_t cpu;                     /* run-queue affinity/current CPU */
    uint32_t state;
    uint32_t block_reason;
    uint32_t timeslice;

    int32_t priority;

    bool preemptible;
    bool exited;
    bool joined;
    bool off_cpu;             /* set once the thread has left its kernel stack */

    char name[O0_THREAD_NAME_MAX];

    void *user_ptr;
    uint64_t gs_base;
    uint64_t fs_base;

    /* Weighted fair queuing (CFS-style). */
    uint64_t vruntime;    /* virtual runtime, scaled by VRUNTIME_SCALE */
    uint32_t weight;      /* scheduling weight (inverse of nice) */
    uint64_t cpu_ticks;   /* scheduler ticks this thread was current, any CPU */
};

struct o0_process {
    struct o0_object obj;
    uint32_t pid;
    bool in_use;
    bool user;
    uint32_t thread_count;
    char name[O0_PROCESS_NAME_MAX];
    o0_as_t *as;
    struct o0_handle_table *handles;
    struct o0_budget *budget;
    uint64_t bootstrap_handle;
};

/* Thread registry (thread.c). */
struct o0_thread *o0_thread_alloc_slot(void);
void o0_thread_release_slot(struct o0_thread *thread);
void o0_thread_reap_detached(void);
/* Wake handshake bits (struct o0_thread::wake_state). */
#define O0_WAKE_PENDING 1u
#define O0_WAKE_OFFPUB 2u

/* Prints every live thread slot; for timeout diagnostics. */
void o0_thread_dump_all(void);
/* Frees the kernel stack and, when the last thread leaves, the process and its
 * user address space. The thread must not be running. */
void o0_thread_free_resources(struct o0_thread *thread);
struct o0_thread *o0_thread_by_index(uint32_t index);
uint32_t o0_thread_count(void);
void o0_thread_tick(uint64_t now);

/* Called by the thread that is running now; publishes the threads that the
 * previous occupant of this CPU retired. */
void o0_sched_publish_deferred(void);

/* Called by a fresh thread's trampoline: it did not resume in the switch_to()
 * frame that started it, so it clears the per-CPU switch marker. */
void o0_sched_switch_landed(void);

/* One idle-loop iteration: run the next ready thread, or halt until an
 * interrupt. The context switch masks interrupts itself. */
void o0_sched_idle_step(void);

/* Prints the scheduler's own symbol addresses and the current thread state for
 * a fault report. */
void o0_sched_debug_report(void);

/* Per-CPU time accounting, sampled from the ticks that CPU took. Idle ticks are
 * the ticks when that CPU's idle thread was current. */
struct o0_cpu_usage {
    uint64_t total_ticks;
    uint64_t idle_ticks;
    uint32_t busy_permille; /* (total - idle) / total, in 1/1000 units */
    uint32_t ready;         /* threads waiting in this CPU's run queue */
    uint32_t online;
};

bool o0_sched_cpu_usage(uint32_t cpu, struct o0_cpu_usage *out);
void o0_sched_report_cpu_usage(void);

/* Per-thread CPU time, in scheduler ticks, taken from the tick that the CPU
 * owning the running thread recorded. False when no live thread has that id. */
bool o0_thread_cpu_ticks(uint32_t id, uint64_t *ticks);
void o0_thread_report_cpu_usage(void);
void o0_thread_wake(struct o0_thread *thread);
/* Wakes a blocked thread with a result visible to o0_thread_block_result. */
void o0_thread_wake_result(struct o0_thread *thread, int64_t status);
int64_t o0_thread_block_result(void);
bool o0_thread_init_system(void);
/* A ring-3 fault. Returns true if the fault was handled (demand paging) and
 * execution should resume; false if the thread should be killed. */
bool o0_thread_user_fault(uint64_t vector, uint64_t rip,
                          uint64_t cr2, uint64_t error);

/* Scheduler (sched.c). */
void o0_sched_init(void);
O0_NORETURN void o0_sched_start(void);
struct o0_thread *o0_sched_current(void);
void o0_sched_enqueue(struct o0_thread *thread);
/* Run-queue slot for a new thread: 0 for kernel threads, else the next online
 * CPU whose TSS/IST is installed. */
uint32_t o0_sched_place_new(struct o0_thread *thread);
void o0_sched_yield(void);
void o0_sched_block(uint32_t reason);
void o0_sched_tick(void);
uint64_t o0_sched_ticks(void);
/* Total context switches since boot, all CPUs. */
uint64_t o0_sched_switch_count(void);
uint64_t o0_sched_cpu_switch_count(uint32_t cpu);
/* Turns the load balancer on or off. Off is for measurement windows only. */
void o0_sched_set_balancing(bool enabled);
bool o0_sched_balancing_enabled(void);
void o0_sched_set_hz(uint32_t hz);
uint32_t o0_sched_hz(void);
uint32_t o0_sched_ready_count(void);
uint32_t o0_sched_ready_count_cpu(uint32_t cpu);
/* Threads retired on this CPU and not yet published. */
uint32_t o0_sched_deferred_depth(uint32_t cpu);
/* Non-zero while this CPU is inside a context switch. */
uint32_t o0_sched_switch_depth(uint32_t cpu);
/* True when every online CPU has published all retirements and is outside a
 * switch. Used by the lifecycle stress phase. */
bool o0_sched_quiescent(void);
void o0_sched_set_preemption(bool enabled);
bool o0_sched_preemption_enabled(void);
void o0_sched_note_resume(struct o0_thread *thread);
/* Enters the scheduler on an AP. Never returns. */
void o0_sched_ap_start(uint32_t cpu, uint64_t stack_top);
o0_status o0_sched_migrate(struct o0_thread *thread, uint32_t target_cpu);
void o0_sched_resched_ipi(void);

#endif /* O0_THREAD_INTERNAL_H */
