# ADR 0025 — CPU placement better than Windows 8.1 reference

Status: **Accepted — implemented, host-tested, boot-observed.**
Date: 2026-12-12.
Related: ADR 0015 (per-CPU TSS/IST), ADR 0011 (per-CPU scheduling),
`kernel/src/sched.c`, `tests/sched_test.c`,
`docs/research/cpu-hardware-windows81-and-linux.md`.

## Requirement

Ozero spreads ring-3 threads across online CPUs that have their own
TSS/IST (`tss_ready`, ADR 0015). Windows 8.1 is the reference for that
behavior. The question was whether Ozero should stop at "like 8.1" or go
further. This ADR says Ozero goes further, on Ozero's own terms.

## Competing designs

1. Round robin (P2). Each new user thread gets the next online CPU with
   `tss_ready`. Simple. Does not look at load.
2. Least-busy placement. Each new user thread goes to the online CPU with
   `tss_ready` that has the fewest ready threads. Better balance, more
   code.
3. Load balancer only (no placement rule). Keep new threads on CPU 0 and
   let the balancer move them later. Simpler placement, slower first run.

## Effect on Ozero-native execution

- Option 2 keeps the same Ozero-native model: threads, run queues and
  TSS/IST per CPU. It only changes the pick rule. No Linux or Windows
  interface is imported.
- Windows compatibility stays independent. The compat layer can still pin
  or spread threads by its own rule later.

## Effect on independent Windows compatibility

None. The compat layer is not changed.

## Open question and answer

Should "least busy" use run-queue depth or the busy share from
`o0_sched_cpu_usage`? **Run-queue depth.** It is cheaper, it needs no
extra counter, and it is the same value the load balancer already reads.
The busier rule can move to busy share when per-CPU tick accounting has
more than one sample per balance pass.

## Decision

Option 2 is implemented in `o0_sched_place_new()`:

1. Collect the CPUs that are online and have `tss_ready` set.
2. Take the smallest ready-queue depth among them.
3. Break a tie in round-robin order, from the atomic cursor
   `next_user_cpu`, so equal loads still land on different CPUs.
4. Fall back to CPU 0 when no CPU is eligible. A kernel thread always
   starts on CPU 0.

The periodic load balancer may move a ready thread later. It prefers a
kernel thread. It moves a user thread only to a CPU with `tss_ready` set.
`o0_sched_migrate()` returns `O0_EBUSY` for a user thread whose target CPU
has no TSS/IST (ADR 0015, test plan item 6).

## Evidence

Host (`d4b5ed4`, local gcc 13.3.0):

- `make kernel` exit 0.
- `make test` exit 0; scheduler tests 7/7, including
  `user thread placement across CPUs`. The test checks the CPU-0 fallback
  without `tss_ready`, the load-aware pick, the round-robin tie-break, and
  the `O0_EBUSY` refusal.

QEMU/CI (commit `d4b5ed4`, run 48608018156; read from the serial logs on
`ci-evidence`):

- Nine multi-CPU cells print `OZERO: ring3 thread on cpu=1`:
  `bios`/`uefi` × `qemu64`/`Haswell-v1`/`max` at `-smp 2`, and the three
  `-smp 2` storage cells (`ahci`, `nvme`, `virtio`).
- Each of those cells also prints `ring3 thread on cpu=0`,
  `spawn syscall OK`, `wave3 done spawner status=0` and
  `smp concurrency stress complete`, and has no `EXCEPTION` line.
- The `-smp 1` cells print `cpu=0` only. That is correct.
- The run is red in one cell only, `lock-order-boot`. It stops at the
  long-standing intermittent `#GP` in `o0_sched_publish_deferred`, which
  is older than this ADR and not caused by the placement rule. See
  `docs/handoff.md`.

Physical hardware: not run. No claim is made for a real Core 2 machine.

## What is "like 8.1" and what is "beyond 8.1"

| Point | Windows 8.1 | Ozero | Position |
|---|---|---|---|
| Ring-3 threads on every CPU | Yes, when the processor can take them | Yes, gated on `tss_ready` | equal |
| Pick rule for a new thread | Round robin over processors | Least busy ready queue, round-robin tie-break | **beyond** |
| Balance after start | Per-processor queues, idle-based pull | BSP balance pass every 10 ticks, TSS gate | partial |
| Topology (SMT, shared cache) | Yes, processor groups and core sharing | Not yet | gap |
| Per-thread CPU time | Yes (`GetThreadTimes`) | Per-CPU only | gap |
| Idle and power states | C-states and P-states through the power manager | `sti; hlt` only | gap |

The rule is "beyond" in the sense Ozero chooses the least busy CPU instead
of the next CPU in a fixed order. It does not claim a measured throughput
win: Ozero has no benchmark that compares both rules on the same boot.

## Amendment (2026-12-12): topology-aware tie-break

CPUID topology is now recorded at boot (leaf 0xB, else leaf 4, else leaf 1),
and `o0_cpu_share_core()` tells an SMT sibling from a separate core. In the
tie-break pass of `o0_sched_place_new()` the first pass skips a CPU that shares
a core with the previous placement; the second pass accepts a sibling when no
other eligible CPU has the same smallest queue. The rule is still least-busy;
the tie-break now avoids putting two threads on one core while another core is
idle.

Evidence on `466e0d8`, CI run 48985897950 (24/24 jobs success):

- All six `-smp 4` boot cells print `OZERO: ring3 thread on cpu=1`, `cpu=2` and
  `cpu=3`, and every cell prints `OZERO: cpu topology` for each online CPU.
- All 18 boot cells print `OZERO: thread usage` with per-thread tick counts.
- No boot log has an `EXCEPTION` line in this run.
- QEMU reports one thread per core in these cells, so this run proves
  placement across four cores. It does not prove the new tie-break on a real
  SMT machine; that needs physical hardware.

## Not claimed

- No speed measurement. No benchmark proves the new rule is faster.
- CPU 2 and CPU 3 are proven only in QEMU with `-smp 4`. No physical
  quad-core machine was run.
- The one red cell is an open fault. It is not fixed by this ADR.
