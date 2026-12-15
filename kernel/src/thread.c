/* Ozero kernel - processes and threads.
 *
 * Kernel threads run in ring 0 with a dedicated kernel stack. User threads run
 * in ring 3 on a private user address space and re-enter the kernel through
 * SYSCALL or an interrupt. Each thread owns a kernel stack mapped with a guard
 * page below it, so TSS.RSP0 has a valid target on every ring transition.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ozero/budget.h"
#include "ozero/cpu.h"
#include "ozero/endpoint.h"
#include "ozero/handle.h"
#include "ozero/irq.h"
#include "ozero/object.h"
#include "ozero/mm.h"
#include "ozero/status.h"
#include "ozero/sync.h"
#include "ozero/thread.h"
#include "ozero/types.h"
#include "ozero/uapi.h"
#include "ozero/user.h"

#include "serial.h"
#include "thread_internal.h"

static struct o0_thread thread_table[O0_MAX_THREADS];
static struct o0_process process_table[O0_MAX_PROCESSES];
static uint32_t next_thread_id = 1;
static uint32_t next_pid = 1;

/* A user thread may run on any CPU now, and a ring-3 thread can create threads
 * and processes. The thread and process tables are plain arrays, so the scan
 * for a free slot and the id counter must be exclusive: without this lock two
 * CPUs can take the same slot and run two threads on one kernel stack. */
static o0_spinlock_t table_lock = O0_SPINLOCK_INIT;
static bool thread_system_ready;

/* Entry point for a fresh thread: interrupts are still disabled by the context
 * switch. User threads enter ring 3; kernel threads call their entry normally. */
static void o0_thread_trampoline(void) {
    /* First run of a fresh thread: the switch that brought us here masked
     * interrupts and set the depth marker, which this thread now owns. Publish
     * whatever the previous occupant of this CPU retired before enabling
     * interrupts. */
    o0_sched_switch_landed();
    o0_sched_publish_deferred();
    __asm__ volatile ("sti" : : : "memory");

    struct o0_thread *self = o0_sched_current();
    if (self == NULL) {
        o0_thread_exit(1);
    }
    if (self->user) {
        o0_user_enter(self->user_entry, self->user_rsp, self->user_arg0,
                      self->user_arg1, self->user_arg2);
    }
    void (*entry)(void *) = self->entry;
    void *arg = self->arg;
    if (entry != NULL) {
        entry(arg);
    }
    o0_thread_exit(0);
}

bool o0_thread_init_system(void) {
    if (thread_system_ready) {
        return false;
    }
    for (size_t i = 0; i < O0_MAX_THREADS; ++i) {
        thread_table[i].state = O0_THREAD_UNUSED;
        thread_table[i].cpu = 0;
        thread_table[i].proc = NULL;
        thread_table[i].rsp = 0;
        thread_table[i].next_ready = NULL;
        thread_table[i].join_waiter = NULL;
        thread_table[i].kstack_base = 0;
        thread_table[i].kstack_pages = 0;
        thread_table[i].kernel_stack_top = 0;
        thread_table[i].user = false;
        thread_table[i].wake_state = 0;
        thread_table[i].name[0] = '\0';
    }
    for (size_t i = 0; i < O0_MAX_PROCESSES; ++i) {
        process_table[i].in_use = false;
        process_table[i].as = NULL;
        process_table[i].pid = 0;
        process_table[i].user = false;
        process_table[i].thread_count = 0;
        process_table[i].name[0] = '\0';
        process_table[i].handles = NULL;
        process_table[i].budget = NULL;
    }
    next_thread_id = 1;
    next_pid = 1;
    thread_system_ready = true;
    return true;
}

/* Takes the table lock and claims the slot as READY before it releases it, so
 * no other CPU can pick the same slot while this one initialises it. */
static struct o0_thread *claim_thread_slot(struct o0_process *proc) {
    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&table_lock);
    struct o0_thread *thread = o0_thread_alloc_slot();
    if (thread != NULL) {
        thread->id = next_thread_id++;
        thread->state = O0_THREAD_READY;
        if (proc != NULL) {
            ++proc->thread_count;
        }
    }
    o0_spin_unlock(&table_lock);
    o0_irq_restore(irq);
    return thread;
}

static void release_thread_slot(struct o0_thread *thread) {
    if (thread == NULL) {
        return;
    }
    o0_irq_state_t irq = o0_irq_save();
    o0_spin_lock(&table_lock);
    o0_thread_release_slot(thread);
    o0_spin_unlock(&table_lock);
    o0_irq_restore(irq);
}

struct o0_thread *o0_thread_alloc_slot(void) {
    for (size_t i = 0; i < O0_MAX_THREADS; ++i) {
        if (thread_table[i].state == O0_THREAD_UNUSED) {
            return &thread_table[i];
        }
    }
    return NULL;
}

void o0_thread_release_slot(struct o0_thread *thread) {
    if (thread == NULL) {
        return;
    }
    thread->state = O0_THREAD_UNUSED;
    thread->cpu = 0;
    thread->proc = NULL;
    thread->entry = NULL;
    thread->arg = NULL;
    thread->next_ready = NULL;
    thread->join_waiter = NULL;
    thread->stack_base = 0;
    thread->stack_size = 0;
    thread->kstack_base = 0;
    thread->kstack_pages = 0;
    thread->kernel_stack_top = 0;
    thread->rsp = 0;
    thread->user = false;
    thread->user_entry = 0;
    thread->user_rsp = 0;
    thread->user_arg0 = 0;
    thread->user_arg1 = 0;
    thread->user_arg2 = 0;
    thread->wake_status = 0;
    thread->wake_state = 0;
    thread->detached = false;
    thread->exited = false;
    thread->joined = false;
    thread->off_cpu = false;
    thread->name[0] = '\0';
    thread->vruntime = 0;
    thread->weight = 1024;
}

struct o0_thread *o0_thread_by_index(uint32_t index) {
    if (index >= O0_MAX_THREADS) {
        return NULL;
    }
    if (thread_table[index].state == O0_THREAD_UNUSED) {
        return NULL;
    }
    return &thread_table[index];
}

uint32_t o0_thread_count(void) {
    uint32_t count = 0;
    for (size_t i = 0; i < O0_MAX_THREADS; ++i) {
        if (thread_table[i].state != O0_THREAD_UNUSED) {
            ++count;
        }
    }
    return count;
}

static void copy_name(char *dst, size_t capacity, const char *src) {
    size_t i = 0;
    if (src != NULL) {
        for (; i + 1 < capacity && src[i] != '\0'; ++i) {
            dst[i] = src[i];
        }
    }
    dst[i] = '\0';
}

/* Wakes a blocked thread, or records the wake if it has not blocked yet.
 * Without the second case a waker on another CPU can pass between the
 * target's condition check and its o0_sched_block(), and the wake is lost:
 * the target then sleeps forever and, for the mutex, owns a lock nobody will
 * release. */
static void wake_locked(struct o0_thread *thread, bool have_status,
                        int64_t status) {
    if (thread == NULL) {
        return;
    }
    if (have_status) {
        thread->wake_status = status;
    }
    for (;;) {
        uint32_t state = __atomic_load_n(&thread->wake_state, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&thread->state, __ATOMIC_ACQUIRE) == O0_THREAD_BLOCKED &&
            (state & O0_WAKE_OFFPUB) != 0u) {
            /* The thread has left its stack: queueing it now cannot run it on
             * two CPUs. */
            thread->state = O0_THREAD_READY;
            thread->block_reason = O0_BLOCK_NONE;
            o0_sched_enqueue(thread);
            return;
        }
        /* Still running, or blocked but not yet off its stack. Record the wake
         * for whoever completes the transition. */
        if (__atomic_compare_exchange_n(&thread->wake_state, &state,
                                        state | O0_WAKE_PENDING, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
}

void o0_thread_wake(struct o0_thread *thread) {
    o0_irq_state_t irq = o0_irq_save();
    wake_locked(thread, false, 0);
    o0_irq_restore(irq);
}

void o0_thread_wake_result(struct o0_thread *thread, int64_t status) {
    o0_irq_state_t irq = o0_irq_save();
    wake_locked(thread, true, status);
    o0_irq_restore(irq);
}

int64_t o0_thread_block_result(void) {
    struct o0_thread *self = o0_sched_current();
    if (self == NULL) {
        return 0;
    }
    int64_t status = self->wake_status;
    self->wake_status = 0;
    return status;
}

/* ---------- processes ---------- */

static void process_obj_destroy(struct o0_object *object) {
    struct o0_process *proc = (struct o0_process *)object;
    if (proc->handles != NULL) {
        for (size_t i = 0; i < O0_HANDLE_MAX; ++i) {
            if (proc->handles->entries[i].active &&
                proc->handles->entries[i].object != NULL &&
                proc->handles->entries[i].object->type == O0_OBJ_ENDPOINT) {
                o0_endpoint_holder_gone(
                    (struct o0_endpoint *)proc->handles->entries[i].object);
            }
        }
    }
    o0_as_t *as = proc->as;
    bool user = proc->user;
    proc->as = NULL;
    if (user && as != NULL && as != o0_as_kernel()) {
        o0_as_destroy(as);
    }
    struct o0_handle_table *handles = proc->handles;
    proc->handles = NULL;
    if (handles != NULL) {
        o0_handle_table_destroy(handles);
    }
    struct o0_budget *budget = proc->budget;
    proc->budget = NULL;
    if (budget != NULL) {
        o0_object_unref(&budget->obj);
    }
    proc->in_use = false;
    proc->user = false;
    proc->thread_count = 0;
    proc->name[0] = '\0';
}

O0_NODISCARD o0_status o0_process_create(const char *name, o0_as_t *as,
                                         struct o0_budget *budget,
                                         o0_process_t **out) {
    if (out == NULL) {
        return O0_EINVAL;
    }
    struct o0_budget *use_budget = budget != NULL ? budget : o0_budget_root();
    if (use_budget == NULL) {
        return O0_ENOMEM;
    }
    struct o0_process *proc = NULL;
    o0_irq_state_t table_irq = o0_irq_save();
    o0_spin_lock(&table_lock);
    for (size_t i = 0; i < O0_MAX_PROCESSES; ++i) {
        if (!process_table[i].in_use) {
            proc = &process_table[i];
            /* Claim the slot here: the initialisation below runs with the lock
             * released, and a second CPU must not pick the same slot. */
            proc->in_use = true;
            proc->pid = next_pid++;
            break;
        }
    }
    o0_spin_unlock(&table_lock);
    o0_irq_restore(table_irq);
    if (proc == NULL) {
        return O0_ENOMEM;
    }

    proc->as = as != NULL ? as : o0_as_kernel();
    proc->user = false;
    proc->thread_count = 0;
    proc->handles = NULL;
    proc->budget = use_budget;
    o0_object_ref(&use_budget->obj);

    o0_status st = o0_object_init_static(&proc->obj, O0_OBJ_PROCESS, use_budget,
                                         sizeof(struct o0_process),
                                         process_obj_destroy);
    if (st != O0_OK) {
        proc->budget = NULL;
        proc->in_use = false;
        o0_object_unref(&use_budget->obj);
        return st;
    }

    st = o0_handle_table_create(use_budget, &proc->handles);
    if (st != O0_OK) {
        proc->handles = NULL;
        o0_object_unref(&proc->obj);
        return st;
    }
    uint64_t budget_handle = 0;
    st = o0_handle_install(proc->handles, &use_budget->obj,
                           O0_RIGHT_BUDGET_DEFAULT, &budget_handle);
    if (st != O0_OK) {
        o0_object_unref(&proc->obj);
        return st;
    }
    proc->bootstrap_handle = budget_handle;

    copy_name(proc->name, sizeof(proc->name), name);
    *out = proc;
    return O0_OK;
}

void o0_process_destroy(o0_process_t *proc) {
    if (proc == NULL || !proc->in_use) {
        return;
    }
    o0_object_unref(&proc->obj);
}

o0_process_t *o0_process_current(void) {
    struct o0_thread *self = o0_sched_current();
    return self != NULL ? self->proc : NULL;
}

o0_as_t *o0_process_as(o0_process_t *proc) {
    if (proc == NULL) {
        return NULL;
    }
    return proc->as;
}

const char *o0_process_name(const o0_process_t *proc) {
    if (proc == NULL) {
        return "";
    }
    return proc->name;
}

/* ---------- threads ---------- */

O0_NODISCARD o0_status o0_thread_create(o0_process_t *proc,
                                        const struct o0_thread_attr *attr,
                                        o0_thread_t **out) {
    if (attr == NULL) {
        return O0_EINVAL;
    }
    bool user = (attr->flags & O0_THREAD_FLAG_USER) != 0;
    if (!user && attr->entry == NULL) {
        return O0_EINVAL;
    }
    if (user) {
        uint64_t rip = attr->user_entry;
        uint64_t rsp = attr->user_rsp;
        if (rip < O0_USER_NULL_GUARD_END || rip >= O0_USER_LIMIT ||
            rsp < O0_USER_NULL_GUARD_END || rsp > O0_USER_LIMIT) {
            return O0_EINVAL;
        }
    }
    if (!thread_system_ready) {
        return O0_EINVAL;
    }

    struct o0_thread *thread = claim_thread_slot(proc);
    if (thread == NULL) {
        return O0_ENOMEM;
    }

    size_t stack_pages = O0_THREAD_STACK_PAGES;
    if (attr->stack_size != 0) {
        size_t requested = O0_ALIGN_UP(attr->stack_size, O0_PAGE_SIZE) >> O0_PAGE_SHIFT;
        if (requested > stack_pages) {
            stack_pages = requested;
        }
    }
    if (stack_pages > 32u) {
        stack_pages = 32u;
    }

    struct o0_budget *budget = proc != NULL ? proc->budget : o0_budget_root();
    o0_vaddr_t stack = 0;
    o0_status st = o0_kstack_alloc(stack_pages, budget, &stack);
    if (st != O0_OK) {
        if (proc != NULL && proc->thread_count > 0) {
            o0_irq_state_t count_irq = o0_irq_save();
            o0_spin_lock(&table_lock);
            --proc->thread_count;
            o0_spin_unlock(&table_lock);
            o0_irq_restore(count_irq);
        }
        release_thread_slot(thread);
        return st;
    }
    size_t stack_size = stack_pages << O0_PAGE_SHIFT;
    uint64_t stack_top = (uint64_t)stack + stack_size;

    /* Build the initial frame consumed by x86_64_context_switch:
     * [rbx][rbp][r12][r13][r14][r15][entry]. */
    uint64_t *sp = (uint64_t *)(O0_ALIGN_DOWN(stack_top, 16) - 8u);
    *--sp = (uint64_t)(uintptr_t)o0_thread_trampoline;
    *--sp = 0; /* r15 */
    *--sp = 0; /* r14 */
    *--sp = 0; /* r13 */
    *--sp = 0; /* r12 */
    *--sp = 0; /* rbp */
    *--sp = 0; /* rbx */

    thread->rsp = (uint64_t)(uintptr_t)sp;
    thread->next_ready = NULL;
    thread->wait_next = NULL;
    thread->join_waiter = NULL;
    thread->proc = proc;
    thread->entry = user ? NULL : attr->entry;
    thread->arg = attr->arg;
    thread->stack_base = stack;
    thread->stack_size = stack_size;
    thread->kstack_base = stack;
    thread->kstack_pages = stack_pages;
    thread->kernel_stack_top = stack_top;
    thread->user = user;
    thread->user_entry = user ? attr->user_entry : 0;
    thread->user_rsp = user ? attr->user_rsp : 0;
    thread->user_arg0 = user ? attr->user_arg0 : 0;
    thread->user_arg1 = user ? attr->user_arg1 : 0;
    thread->user_arg2 = user ? attr->user_arg2 : 0;
    thread->wake_status = 0;
    thread->wake_state = 0;
    thread->detached = (attr->flags & O0_THREAD_FLAG_DETACHED) != 0;
    thread->wake_tick = 0;
    thread->exit_status = 0;
    /* A user thread spreads to the next CPU that can take one; a kernel thread
     * starts on the boot processor. */
    thread->cpu = o0_sched_place_new(thread);
    thread->state = O0_THREAD_READY;
    thread->block_reason = O0_BLOCK_NONE;
    thread->timeslice = 5;
    thread->priority = attr->priority;
    thread->preemptible = true;
    thread->exited = false;
    thread->joined = false;
    thread->off_cpu = false;
    thread->user_ptr = NULL;
    thread->gs_base = 0;
    thread->fs_base = 0;
    thread->vruntime = 0;
    thread->weight = 1024; /* default weight for nice=0 */
    copy_name(thread->name, sizeof(thread->name),
              attr->name != NULL ? attr->name : "thread");

    o0_sched_enqueue(thread);
    if (out != NULL) {
        *out = thread;
    }
    return O0_OK;
}

/* Releases everything a finished thread owns. The caller must not be the
 * thread itself (it is still mapped to its own kernel stack). */
void o0_thread_free_resources(struct o0_thread *thread) {
    if (thread == NULL) {
        return;
    }
    struct o0_process *proc = thread->proc;
    struct o0_budget *budget = proc != NULL ? proc->budget : o0_budget_root();
    if (thread->kstack_base != 0) {
        o0_kstack_free(thread->kstack_base, thread->kstack_pages, budget);
        thread->kstack_base = 0;
        thread->kstack_pages = 0;
        thread->kernel_stack_top = 0;
    }
    thread->proc = NULL;
    bool destroy_proc = false;
    if (proc != NULL) {
        o0_irq_state_t count_irq = o0_irq_save();
        o0_spin_lock(&table_lock);
        if (proc->thread_count > 0) {
            --proc->thread_count;
        }
        destroy_proc = proc->thread_count == 0;
        o0_spin_unlock(&table_lock);
        o0_irq_restore(count_irq);
        /* Destroy outside the lock: it releases handles, address spaces and
         * budgets, which take their own locks. */
        if (destroy_proc) {
            o0_process_destroy(proc);
        }
    }
}

/* Prints every live thread slot. Used when boot validation gives up waiting,
 * so a hang names the thread and state that caused it instead of a bare
 * timeout. */
void o0_thread_dump_all(void) {
    for (size_t i = 0; i < O0_MAX_THREADS; ++i) {
        struct o0_thread *thread = &thread_table[i];
        if (thread->state == O0_THREAD_UNUSED) {
            continue;
        }
        o0_serial_puts("OZERO: thread dump id=");
        o0_serial_dec(thread->id);
        o0_serial_puts(" name=");
        o0_serial_puts(thread->name[0] != '\0' ? thread->name : "?");
        o0_serial_puts(" state=");
        o0_serial_dec(thread->state);
        o0_serial_puts(" block=");
        o0_serial_dec(thread->block_reason);
        o0_serial_puts(" cpu=");
        o0_serial_dec(thread->cpu);
        o0_serial_puts(" detached=");
        o0_serial_dec(thread->detached ? 1u : 0u);
        o0_serial_puts(" joined=");
        o0_serial_dec(thread->joined ? 1u : 0u);
        o0_serial_puts(" offcpu=");
        o0_serial_dec(thread->off_cpu ? 1u : 0u);
        o0_serial_puts(" wakestate=");
        o0_serial_dec(thread->wake_state);
        o0_serial_puts(" ticks=");
        o0_serial_dec(thread->cpu_ticks);
        o0_serial_puts("\n");
    }
}

void o0_thread_reap_detached(void) {
    /* A CPU may reclaim only its own zombies. In particular, the BSP must not
     * free an AP thread's stack while that AP is still running its exit loop.
     * The AP calls this again from its scheduler loop after switching away. */
    uint32_t cpu = o0_cpu_index();
    for (size_t i = 0; i < O0_MAX_THREADS; ++i) {
        struct o0_thread *thread = &thread_table[i];
        if (thread->state != O0_THREAD_EXITED || !thread->detached ||
            thread->joined || thread->join_waiter != NULL ||
            thread->cpu != cpu || thread == o0_sched_current() ||
            !__atomic_load_n(&thread->off_cpu, __ATOMIC_ACQUIRE)) {
            continue;
        }
        o0_thread_free_resources(thread);
        release_thread_slot(thread);
    }
}

bool o0_thread_user_fault(uint64_t vector, uint64_t rip,
                          uint64_t cr2, uint64_t error) {
    /* Only page faults can be demand-paged. Protection violations and other
     * exceptions are fatal to the faulting thread. */
    if (vector != 14 || (error & 1u) != 0u) {
        o0_serial_puts("OZERO: user fault contained vector=");
        o0_serial_dec(vector);
        o0_serial_puts(" rip=");
        o0_serial_hex(rip);
        o0_serial_puts(" cr2=");
        o0_serial_hex(cr2);
        o0_serial_puts(" error=");
        o0_serial_hex(error);
        o0_serial_putc('\n');
        o0_thread_exit(-1);
        __builtin_unreachable();
    }

    struct o0_thread *me = o0_sched_current();
    if (me == NULL || me->proc == NULL || me->proc->as == NULL) {
        o0_thread_exit(-1);
        __builtin_unreachable();
    }

    /* Demand paging: try to back a lazy page at the faulting address. */
    o0_status st = o0_as_fault_in(me->proc->as, cr2 & O0_PAGE_MASK);
    if (st == O0_OK) {
        return true; /* page backed; re-execute the faulting instruction */
    }

    /* Not a lazy page: the fault is genuine. Kill the thread. */
    o0_serial_puts("OZERO: user fault contained vector=");
    o0_serial_dec(vector);
    o0_serial_puts(" rip=");
    o0_serial_hex(rip);
    o0_serial_puts(" cr2=");
    o0_serial_hex(cr2);
    o0_serial_puts(" error=");
    o0_serial_hex(error);
    o0_serial_putc('\n');
    o0_thread_exit(-1);
    __builtin_unreachable();
}

O0_NORETURN void o0_thread_exit(int status) {
    o0_irq_state_t irq = o0_irq_save();
    struct o0_thread *me = o0_sched_current();

    if (me != NULL) {
        me->state = O0_THREAD_EXITED;
        me->exited = true;
        me->exit_status = status;
        me->block_reason = O0_BLOCK_NONE;

        struct o0_thread *waiter = me->join_waiter;
        if (waiter != NULL) {
            /* Keep join_waiter set until the joiner has the exit status and
             * marks the thread joined. o0_thread_reap_detached() skips any
             * thread with a joiner, so the slot cannot be freed and reused
             * under the joiner. */
            o0_thread_wake(waiter);
        }
    }
    o0_irq_restore(irq);

    /* A thread never runs again once it is EXITED, so this loop only ever
     * reaches the scheduler and then another thread's stack. */
    for (;;) {
        o0_sched_yield();
        o0_cpu_idle();
    }
}

o0_status o0_thread_join(o0_thread_t *thread, int *status) {
    if (thread == NULL) {
        return O0_EINVAL;
    }
    struct o0_thread *self = o0_sched_current();
    if (thread == self) {
        return O0_EINVAL;
    }

    for (;;) {
        o0_irq_state_t irq = o0_irq_save();
        if (thread->exited) {
            o0_irq_restore(irq);
            break;
        }
        /* Register and block in the same interrupt-disabled section: the target
         * sets `exited` and wakes its waiter under the same lock, so an exit
         * between the test and the block cannot be missed. */
        thread->join_waiter = self;
        o0_sched_block(O0_BLOCK_JOIN);
        o0_irq_restore(irq);
    }

    /* Publish `joined` before releasing the joiner, so the reaper cannot free
     * the thread between the two when it is also detached. */
    o0_irq_state_t irq = o0_irq_save();
    if (status != NULL) {
        *status = thread->exit_status;
    }
    thread->joined = true;
    thread->join_waiter = NULL;
    o0_irq_restore(irq);

    /* An exiting thread marks itself EXITED and then switches away. Until that
     * switch is complete it still runs on its own kernel stack, so freeing the
     * stack here would hand the memory to a new thread that then writes over
     * the exiting thread's frame. Wait until the CPU that ran it published it
     * as off-CPU. */
    for (;;) {
        o0_irq_state_t wait_irq = o0_irq_save();
        bool left = __atomic_load_n(&thread->off_cpu, __ATOMIC_ACQUIRE);
        o0_irq_restore(wait_irq);
        if (left) {
            break;
        }
        o0_thread_yield();
    }

    o0_thread_free_resources(thread);
    release_thread_slot(thread);
    return O0_OK;
}

o0_thread_t *o0_thread_self(void) {
    return o0_sched_current();
}

o0_process_t *o0_thread_process(const o0_thread_t *thread) {
    if (thread == NULL) {
        return NULL;
    }
    return thread->proc;
}

const char *o0_thread_name(const o0_thread_t *thread) {
    if (thread == NULL) {
        return "";
    }
    return thread->name;
}

void o0_thread_yield(void) {
    o0_sched_yield();
}

o0_status o0_thread_migrate(o0_thread_t *thread, uint32_t cpu) {
    return o0_sched_migrate(thread, cpu);
}

void o0_thread_sleep_ns(uint64_t ns) {
    uint32_t hz = o0_sched_hz();
    if (ns == 0 || hz == 0) {
        o0_sched_yield();
        return;
    }

    uint64_t ticks = (ns / 1000000ull) * hz / 1000ull;
    if (ticks == 0) {
        ticks = 1;
    }

    o0_irq_state_t irq = o0_irq_save();
    struct o0_thread *me = o0_sched_current();
    if (me == NULL) {
        o0_irq_restore(irq);
        return;
    }
    me->wake_tick = o0_sched_ticks() + ticks;
    o0_sched_block(O0_BLOCK_SLEEP);
    me->wake_tick = 0;
    o0_irq_restore(irq);
}

bool o0_thread_cpu_ticks(uint32_t id, uint64_t *ticks) {
    if (ticks == NULL) {
        return false;
    }
    o0_irq_state_t irq = o0_irq_save();
    bool found = false;
    for (size_t i = 0; i < O0_MAX_THREADS; ++i) {
        struct o0_thread *thread = &thread_table[i];
        if (thread->state == O0_THREAD_UNUSED || thread->id != id) {
            continue;
        }
        *ticks = __atomic_load_n(&thread->cpu_ticks, __ATOMIC_ACQUIRE);
        found = true;
        break;
    }
    o0_irq_restore(irq);
    return found;
}

void o0_thread_report_cpu_usage(void) {
    o0_irq_state_t irq = o0_irq_save();
    for (size_t i = 0; i < O0_MAX_THREADS; ++i) {
        struct o0_thread *thread = &thread_table[i];
        if (thread->state == O0_THREAD_UNUSED) {
            continue;
        }
        uint64_t ticks = __atomic_load_n(&thread->cpu_ticks, __ATOMIC_ACQUIRE);
        if (ticks == 0u) {
            continue;
        }
        o0_serial_puts("OZERO: thread usage id=");
        o0_serial_dec(thread->id);
        o0_serial_puts(" cpu=");
        o0_serial_dec(thread->cpu);
        o0_serial_puts(" ticks=");
        o0_serial_dec(ticks);
        o0_serial_puts(" state=");
        o0_serial_dec(thread->state);
        o0_serial_puts(" name=");
        o0_serial_puts(thread->name);
        o0_serial_puts("\n");
    }
    o0_irq_restore(irq);
}

void o0_thread_tick(uint64_t now) {
    for (size_t i = 0; i < O0_MAX_THREADS; ++i) {
        struct o0_thread *thread = &thread_table[i];
        if (thread->state != O0_THREAD_BLOCKED ||
            thread->block_reason != O0_BLOCK_SLEEP) {
            continue;
        }
        if (thread->wake_tick != 0 && now >= thread->wake_tick) {
            thread->wake_tick = 0;
            thread->state = O0_THREAD_READY;
            thread->block_reason = O0_BLOCK_NONE;
            o0_sched_enqueue(thread);
        }
    }
}

O0_NODISCARD o0_status o0_thread_set_user_pointer(o0_thread_t *thread, void *ptr) {
    if (thread == NULL) {
        return O0_EINVAL;
    }
    thread->user_ptr = ptr;
    return O0_OK;
}

void *o0_thread_user_pointer(const o0_thread_t *thread) {
    return thread != NULL ? thread->user_ptr : NULL;
}

O0_NODISCARD o0_status o0_thread_set_gs_base(o0_thread_t *thread, uint64_t base) {
    if (thread == NULL) {
        return O0_EINVAL;
    }
    thread->gs_base = base;
    return O0_OK;
}

O0_NODISCARD o0_status o0_thread_set_fs_base(o0_thread_t *thread, uint64_t base) {
    if (thread == NULL) {
        return O0_EINVAL;
    }
    thread->fs_base = base;
    return O0_OK;
}
