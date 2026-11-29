# ADR 0025: P3 scheduler and parallel-execution reliability

- Status: Proposed; implementation begins on `stage/p3-scheduler-reliability`
- Date: 2026-11-29
- Scope: kernel scheduler, thread placement, wakeups, migration, SMP acceptance tests
- Depends on: P0 CI baseline repair; SMP/AP bring-up and per-CPU TSS/IST

## Context

Ozero already has per-CPU ready queues, weighted virtual-runtime accounting, local-APIC preemption, kernel-thread migration, periodic load balancing, and an SMP stress entry point. These are useful foundations, but they do not yet establish reliable parallel execution.

The current scheduler host test is a single-CPU simulation: its CPU-index stub always returns CPU 0, its online-count stub returns 1, and its spinlock stubs do not provide inter-CPU exclusion. The existing SMP stress test is a boot-time QEMU test, but its producer/consumer ring is not a valid multi-producer/multi-consumer protocol: multiple workers reserve sequence numbers independently while sharing a boolean ready flag per slot. A passing run therefore cannot establish correct queue ownership or absence of data races.

## Decision

P3 will harden the existing per-CPU scheduler rather than replace it with a new scheduling class. Keep weighted virtual-runtime scheduling unless measurements demonstrate a concrete fairness or latency defect.

The scheduler must enforce these invariants:

1. **Single ownership:** each live thread is exactly one of RUNNING on one CPU, READY on exactly one runqueue, BLOCKED on exactly one wait condition, or terminal/reapable. It must never be simultaneously runnable on two CPUs.
2. **Atomic placement transition:** queue membership, `thread->cpu`, `thread->state`, and the runqueue link are changed under a documented synchronization protocol. No observer may see a thread as READY but lose it between source and destination queues.
3. **Runqueue integrity:** head, tail, count, links, and minimum virtual runtime remain mutually consistent under enqueue, dequeue, wake, yield, migration, stealing, and exit.
4. **Remote reschedule correctness:** a remote CPU is notified when an operation makes a higher-priority or more eligible thread runnable for it; IPI failure must leave ownership and state recoverable.
5. **No stale execution:** a running thread cannot be migrated by changing only its CPU field. The source CPU must relinquish execution before the destination may run it.
6. **Bounded progress:** runnable work is eventually scheduled; blocked work wakes exactly once; join and detached-thread reaping do not free a running stack.
7. **Fairness:** weighted CPU shares converge within a documented tolerance under sustained CPU-bound load, without starvation of lower-weight runnable threads.
8. **CPU eligibility:** user threads may run only on CPUs whose required TSS/IST and address-space activation support is ready.

## Audit findings (source-level; not yet runtime-proven)

- `o0_sched_enqueue()` writes `thread->cpu`, `next_ready`, `weight`, and potentially `vruntime` before acquiring the destination runqueue lock. It also reads `min_vruntime` before taking that lock. Concurrent enqueue, migration, or load balancing can race these accesses.
- `load_balance()` removes a thread from the source queue, releases the source lock, then enqueues it on the destination. This creates a two-phase ownership transfer that needs an explicit migration state or a lock protocol preventing concurrent wake/migrate operations from observing an unqueued READY thread.
- `o0_sched_migrate()` has separate READY and RUNNING paths. The RUNNING path changes `thread->cpu` and sends an IPI to the old CPU; the precise handoff and rollback behavior needs tests for concurrent tick, yield, exit, and IPI failure.
- `o0_sched_ready_count()` and the balancing decision count only READY threads. They do not account for currently running work, CPU capacity, or pinned/eligible work; balancing one thread at a time is a simple heuristic, not a validated load model.
- `tests/sched_test.c` verifies useful single-CPU policy cases, but its stubs cannot validate lock contention, simultaneous queue operations, or actual CPU-local behavior.
- `kernel/src/smp_stress.c` uses an SPSC-style slot protocol with multiple AP workers and the BSP participating in other counters. The ring protocol must be replaced with a correctly synchronized MPMC queue or a deliberately partitioned SPSC test before its result is treated as evidence.

These findings identify test and synchronization risks, not a claim that every path has already failed in a live SMP run.

## Implementation sequence

### P3.0 — Make the tests trustworthy

- Replace the invalid shared ring protocol with a proven bounded MPMC queue protocol (per-slot sequence numbers) or separate single-producer/single-consumer channels.
- Make host scheduler tests model multiple CPU identities and independently inspect each queue.
- Add invariant checks for queue count/link consistency, unique membership, state/queue agreement, and valid CPU ownership.
- Add deterministic tests for enqueue/dequeue, wake-vs-exit, migrate-vs-wake, simultaneous steal, IPI failure, and duplicate enqueue rejection.

### P3.1 — Serialize thread placement

- Define a documented lock order and a single helper for READY-queue ownership transfer.
- Move all runqueue-visible thread-field updates under the appropriate synchronization.
- Make source-to-destination migration atomic from the scheduler's point of view; use a MIGRATING state or ordered dual-runqueue locking only after proving the lock order and interrupt behavior.
- Add remote reschedule notification after publishing newly runnable work.
- Preserve per-CPU IRQ-save semantics and avoid holding runqueue locks across context switches, IPIs, allocation, or blocking operations.

### P3.2 — Validate fairness and load balancing

- Account for runnable and currently running load.
- Respect CPU eligibility and future affinity constraints.
- Add bounded work stealing with a minimum imbalance threshold and migration hysteresis.
- Test equal-priority fairness, weighted shares, wakeup latency, oversubscription, idle-CPU pull, and no-starvation bounds.
- Do not tune heuristics until correctness tests pass.

### P3.3 — QEMU SMP acceptance

Run the same workload with `-smp 1`, `-smp 2`, and `-smp 4` where supported:

- many short-lived and long-lived kernel threads;
- CPU-bound parallel counters with exact expected totals;
- producer/consumer and MPMC queue integrity;
- sleep/wakeup, join, detached reaping, and repeated migration;
- concurrent PMM allocate/free with leak accounting;
- CPU distribution and per-worker progress;
- repeated stress rounds and bounded timeout detection.

Acceptance requires zero lost/duplicated work, zero queue invariant violations, zero leaked resources, no starvation within the test bound, all expected CPUs participating for SMP runs, and repeatable clean serial markers. QEMU evidence is required; host unit tests alone are insufficient.

## Non-goals

- Replacing the scheduler with a global runqueue.
- Introducing NUMA policy before topology support exists.
- Claiming real-hardware weak-memory correctness from QEMU alone.
- Expanding user-thread migration beyond CPUs with fully initialized per-CPU entry state.

## P3.0 implementation notes

The first implementation slice replaces the prior shared `pc_ready[]` protocol, which allowed multiple workers to reserve the same logical stream positions without a correct ownership protocol, with `kernel/src/mpmc_queue.h`. Each slot carries a monotonically advancing sequence value. Producers claim enqueue positions with CAS and publish payloads with release stores; consumers claim dequeue positions with CAS and release slots for reuse. The queue is bounded (64 entries); callers must handle full/empty results.

`tests/mpmc_queue_test.c` exercises the same queue implementation from four producer and four consumer pthreads, sending 200,000 unique values and asserting that every value is observed exactly once. `make test-p3-host` isolates this test and the scheduler host test from unrelated P0 host-suite failures. The CI host-sanitizer job runs this isolated target before the full legacy suite.

The scheduler host test now has a controllable CPU identity and online-CPU count. It verifies per-CPU ready counts, ready-thread migration, CPU-local queue isolation, and the BSP's periodic one-thread balancing behavior. It remains a deterministic sequential scheduler model, not a true concurrent scheduler stress test; the QEMU SMP workload remains the acceptance test for live CPU interaction.

## P3.1 implementation progress (not yet acceptance-tested)

- Added explicit `on_runqueue` ownership, initialized with thread lifecycle state. Enqueue now verifies CPU placement under the target queue lock and suppresses duplicate publication.
- Dequeue publishes `RUNNING` before releasing the runqueue lock, closing the READY-but-already-selected migration window.
- READY migration and periodic balancing now lock source/destination runqueues in ascending CPU order and transfer membership without an unqueued gap.
- Remote queue publication requests a reschedule IPI. A rejected IPI leaves a pending bit for the target CPU's next timer tick.
- Blocked-thread wakeup uses a single-winner atomic state transition; sleep deadlines are published atomically.
- Host evidence: Actions run 46294521034 passed the isolated P3 suite under both ASan/UBSan and ThreadSanitizer: 11 scheduler tests, including blocked/running migration, remote-IPI fallback, and concurrent migration plus load balancing. The host harness links the production `sync.c` spinlocks with lock-order checking enabled and asserts every simulated CPU lock stack unwinds to zero. MPMC delivered 200,000/200,000 unique items exactly once with 4 producers and 4 consumers.
- QEMU blocker: the lock-order boot reaches `kernel heap ready` and faults during root-budget initialization at RIP=CR2=0x73000, before `scheduler initialised`; this prevents P3 runtime acceptance and is not evidence of a scheduler failure.
- Remaining gates: investigate the pre-scheduler boot fault, add deterministic wake/migrate/steal races, and run QEMU SMP 1/2/4. No live SMP correctness claim is made yet.

## Merge gates

- P0 CI build/test failures are repaired first or independently tracked; P3 work remains on its own branch.
- Host tests pass with sanitizers.
- QEMU 1/2/4-CPU acceptance passes.
- Lock-order checker passes.
- No P3 change is merged solely because a single boot or single stress iteration passed.

## Current status

- [x] Source audit recorded.
- [x] P3 invariants and acceptance criteria defined.
- [x] P3.0 MPMC queue protocol replaced with a bounded per-slot sequence-number queue; host stress test uses 4 producers, 4 consumers, 200,000 uniquely identified items and checks exactly-once delivery.\n- [x] P3.0 scheduler host harness now selects CPU identity through a mutable per-test CPU context, checks cross-CPU ready-queue migration, and tests periodic balancing.
- [x] P3.0 isolated P3 host tests passed under ASan/UBSan in Actions run 46292036449: 7 scheduler tests passed; MPMC test delivered 200,000/200,000 items exactly once across 4 producers and 4 consumers.
- [ ] P3.1 placement synchronization hardened.
- [ ] P3.2 fairness/load balancing validated.
- [ ] P3.3 QEMU SMP acceptance complete.
