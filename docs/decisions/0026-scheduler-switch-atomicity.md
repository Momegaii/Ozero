# ADR 0026 — Context-switch atomicity, pending wake and per-CPU accounting

Status: **Accepted — implemented, host-tested, QEMU-verified.**
Date: 2026-12-15.
Related: Issue #21, ADR 0011 (per-CPU scheduling), ADR 0015 (per-CPU TSS/IST),
ADR 0025 (CPU placement), `kernel/src/sched.c`, `kernel/src/thread.c`,
`kernel/src/cpu_verify.c`, `kernel/src/cpu_bench.c`,
`tests/sched_test.c`, `tools/scheduler-stress.sh`.

## Requirement

Issue #21 reports an intermittent kernel fault under SMP: a `#GP` whose
faulting instruction reads address `0x6`, plus hangs where a boot never
finishes. The fault is in the scheduler, not in a driver, and it appears only
with more than one CPU and with threads that block, wake, migrate and exit.
The scheduler must switch threads without ever running two threads on one
stack, must never lose a wakeup, and must let a CPU reclaim a thread that
exited on it. It must also report enough about itself that the next fault of
this class is diagnosable from a serial log instead of a guess.

## Diagnosis

Six separate defects were found, all reproducible and all fixed here. The
first three were found by inspection and by the boot log; the last three were
found by the stress campaign, each one only after the previous fix made the
next reachable.

1. **Deferred publication ran on the wrong stack.** A thread that yields,
   blocks or exits cannot be queued or handed to its joiner until it has left
   its stack. The switch marks it `off_cpu` from a deferred ring, published by
   whichever CPU resumes next. Publishing *after* `x86_64_context_switch`
   returns puts the code on the incoming thread's stack — which is correct
   only if the marker for the *resuming* CPU is cleared there, not the marker
   for the CPU the switch started on. A thread that was migrated while
   off-CPU resumes on a different CPU, so clearing `runqueues[cpu].switch_depth`
   with the captured pre-switch `cpu` left the new CPU marked as "in a switch"
   and the next switch on it panicked (`context switch re-entered`).
2. **Lost wakeups.** A waker that runs between a waiter's condition check and
   `o0_sched_block` marked the waiter READY while it was still RUNNING. The
   waiter then set itself BLOCKED and slept through the wake. Fixed with a
   per-thread `wake_pending` handshake: the waker sets the flag when the
   target is not BLOCKED, and `o0_sched_block` consumes the flag and returns
   instead of sleeping.
3. **Reaping was tied to idleness.** Detached-thread reclamation ran only from
   the BSP tick and from the AP idle loop. A detached thread that exits on an
   AP which then stays busy is never reclaimed, and the BSP may not free
   another CPU's stack, so the wait for "detached child did not exit" timed
   out. Every CPU now reaps its own zombies from its own timer tick.

4. **The mutex waiter list had no cross-CPU lock.** `o0_mutex_lock` and
   `o0_mutex_unlock` pushed and popped `mutex->waiters` with interrupts masked
   on the calling CPU only. Two CPUs unlocking and locking the same mutex at
   the same time lost waiters, and the thread table then showed every lifecycle
   worker blocked on a mutex that nobody owned. The mutex now has a `guard`
   spinlock and the lock path re-checks the state in a loop instead of assuming
   ownership was handed over.
5. **The wake handshake could still lose a wake.** `wake_pending` was checked
   before the block and set by the waker in a separate step, so a waker that
   read `RUNNING` just before the blocker stored `BLOCKED` recorded a wake that
   the blocker had already checked for. `wake_state` is now one atomic word
   with two bits: `O0_WAKE_PENDING` and `O0_WAKE_OFFPUB`. A blocked thread is
   queued by a waker only after the publisher has proved it left its stack;
   until then the wake is recorded and the publisher consumes it. The block
   path also retires itself before switching, so the publication that sets
   `O0_WAKE_OFFPUB` happens on the CPU that resumes, never on the blocker.
6. **`take_next()` did not claim the thread it picked.** It removed the thread
   from the run queue while its state was still `READY`; a concurrent
   `o0_sched_migrate` then found it "ready but not queued", assumed it was free,
   and queued it on another CPU. Two CPUs could run the same thread from one
   stack. `take_next()` now sets `RUNNING` under the run-queue lock, and
   `o0_sched_migrate` falls back to the IPI path when `remove_ready()` reports
   that the thread is no longer queued.

A seventh defect was introduced and removed during this work and is recorded so
it is not repeated: sending a reschedule IPI from `o0_sched_enqueue` to wake an
idle CPU re-enters the switch epilogue from the IPI handler and can ping-pong
between CPUs. The wake latency it was meant to fix is measured instead (see
`wakeup` in the benchmark) and left as a documented gap.

## Competing designs

1. **Mask interrupts across the whole switch, mark the run queue's current
   thread before the stack changes, and publish on resume.** Chosen. The
   critical section is one `cli`/`sti` pair and needs no new lock.
2. **Per-CPU switch lock taken by every switch.** Works, but it adds an
   acquisition to the hottest path and does not by itself stop an interrupt
   from re-entering the switch on the same CPU.
3. **Publish with a bounded spin-wait before the switch.** Waits for the
   outgoing thread to be off-CPU, which is exactly what cannot happen before
   the switch; it deadlocks when the thread being waited for is the one
   switching.
4. **Global scheduler lock.** Simple and correct, but it serialises every
   switch on every CPU. Rejected: per-CPU run queues are an Ozero-native
   design choice (ADR 0011) and this would undo it.

## Decision

- `switch_to()` masks interrupts, refuses to run if the CPU is already inside
  a switch (`switch_depth`), sets `rq->current` and the CPU-local current
  pointer before the stack changes, and only then switches.
- On resume, the *resuming* CPU clears its own `switch_depth` and publishes
  whatever the previous thread deferred. A fresh thread clears the marker
  itself in `o0_sched_switch_landed()`.
- `wake_state` (`O0_WAKE_PENDING`, `O0_WAKE_OFFPUB`) makes "wake before block"
  safe and makes "queue a thread that is still switching" impossible.
- `take_next()` claims the thread it picks, so migration cannot double-queue
  it.
- The mutex guards its state and waiter list with a spinlock and re-checks
  ownership after every wake.
- Every CPU reaps detached threads on its own tick.
- The scheduler exposes `switch_count`, per-CPU switch counts, per-CPU ready
  depth, deferred-ring depth and switch depth. `o0_thread_dump_all()` prints
  every live thread slot; boot validation prints it before giving up on a
  timeout.

This is Ozero's own scheduling contract. Nothing here imports a Linux or
Windows interface; the same rules would apply to any Ozero-native thread.

## Evidence

Host (`make test`, local gcc):

- All suites pass, 0 failures (PMM 9, slab 5, scheduler 10, CPU 6, block 12,
  OzeroFS 10, and the remaining suites), including three new scheduler tests:
  the context switch masks interrupts and refuses a nested switch, a wake that
  arrives before the block is consumed rather than lost, and a blocked thread
  is queued only after the publisher marks it off-stack. A migration to a CPU
  without `tss_ready` still returns `O0_EBUSY`.
- Mutation check: deliberately breaking the `switch_depth` clear and the
  interrupt save made the switch test fail; restoring the fix made it pass.
  The same was done for the `O0_WAKE_OFFPUB` store in the publisher.

QEMU (BIOS, `-machine q35`, TCG, 512 MiB):

- Single boot smoke at `-smp 1`, `-smp 2`, `-smp 4`: PASS, no `EXCEPTION`.
- Stress campaign `tools/scheduler-stress.sh 10`: **60 boots, 60 pass, 0 fail,
  0 timeout** over `qemu64`, `Haswell-v1` and `max` at `-smp 2` and `-smp 4`.
  Each boot runs the full wave3 self-test plus the thread-lifecycle stress,
  CPU accounting, idle-efficiency check and benchmark. The campaign report is
  `build/stress/report.txt`. Earlier campaigns on the same harness failed in
  this order as each defect above was reached: `context switch re-entered`
  (#1), `wave3 detached child did not exit` (#3), all workers blocked on the
  mutex (#4), one worker blocked with a recorded wake nobody consumed (#5), and
  a `bench-noop` thread running on two CPUs (#6). None of these appear in the
  60-boot campaign.
- The three defects above were each observed in a serial log before the fix
  (`context switch re-entered`, `wave3 detached child did not exit`, an IPC
  boot that stopped at `ipc client`) and are absent after it.

Per-CPU accounting, from one `-smp 4` boot after the fix:

```
OZERO: cpu accounting cpu=0 ticks=414 idle=414 busy=0% timer_irqs=414 halts=439 ready=0
OZERO: cpu accounting cpu=1 ticks=418 idle=118 busy=71% timer_irqs=418 halts=121 ready=0
OZERO: cpu accounting cpu=2 ticks=418 idle=417 busy=0% timer_irqs=418 halts=421 ready=0
OZERO: cpu accounting cpu=3 ticks=418 idle=418 busy=0% timer_irqs=418 halts=422 ready=0
OZERO: idle efficiency cpu=1 window_ticks=20 idle_delta=20 timer_delta=20 halt_delta=20 busy=0%
OZERO: irq cpu=0 total=605 timer=464 ipi=141 device=0 unexpected=0
OZERO: irq cpu=2 total=612 timer=468 ipi=144 device=0 unexpected=0
```

The idle window proves the idle CPU does one `hlt` per tick and no other work:
20 ticks, 20 idle ticks, 20 halts, 0% busy.

Benchmark, `tools/cpu-bench.py --runs 3 --smp 4 --cpu qemu64`, median of
three boots (`docs/comparison/results/ozero-bios-qemu64-smp4.json`). TCG, so
these are host-emulation numbers: useful for regression and comparison, not
hardware claims.

| Workload | Unit | Median | Min | Max |
|---|---|---|---|---|
| `alu` | ops/s | 183,823,540 | 180,280,852 | 425,940,384 |
| `mul` | ops/s | 173,925,793 | 169,722,644 | 175,526,644 |
| `memcpy` | bytes/s | 156,563,335 | 153,437,278 | 158,694,681 |
| `memset` | bytes/s | 762,748,085 | 694,738,979 | 765,687,790 |
| `pmm` | ops/s | 65,414 | 28,854 | 70,002 |
| `mutex` | ops/s | 4,107,412 | 4,106,518 | 4,390,283 |
| `yield` | ops/s | 2,506,509 | 2,495,971 | 2,549,199 |
| `ctx` | switches/s | 686,621 | 398,501 | 687,274 |
| `thread` | ops/s | 13,136 | 5,810 | 14,101 |
| `ipi` | ops/s | 27,259 | 27,105 | 28,579 |
| `wakeup` | ns | 29,545 | 1,709 | 49,828 |

The `wakeup` spread is the idle-CPU case: 1.7 us when the waker's CPU picks the
thread immediately, up to about one 10 ms tick when the target CPU is halted.

## Consequences and open items

- **Idle wakeup latency is not fixed.** A thread made ready on a halted CPU
  waits for the next timer tick unless the waker runs there. `wakeup` measures
  it so a future fix has a baseline. The naive IPI fix is unsafe as described
  above; the correct shape is an IPI handler that never re-enters the switch
  epilogue.
- **No stack-scan leak check.** A thread that leaks kernel stack is only
  visible through `o0_thread_dump_all()` counts. A post-quiescence stack scan
  is the next validation step.
- **Per-thread CPU time** is still per-CPU tick accounting plus a per-thread
  counter; it is not yet exposed through an Ozero-native API.
- **Physical hardware** is not validated. Every claim above is TCG on the
  development host.
- **Windows 8.1 and Linux comparison** has the harness and the method
  (`docs/comparison/README.md`) but only the Ozero side is collected here.
