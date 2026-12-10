# ADR 0025 — CPU placement better than Windows 8.1 reference

Status: Implemented (host-tested). CI boot verification pending.

## Requirement

Ozero spreads ring-3 threads across online CPUs that have their own
TSS/IST (`tss_ready`, ADR 0015). Windows 8.1 is the reference for that
behavior. The question is whether Ozero should stop at "like 8.1" or go
further. This ADR proposes that Ozero goes further, on Ozero's own terms.

## Competing designs

1. Round robin (current, P2). Each new user thread gets the next online
   CPU with `tss_ready`. Simple. Does not look at load.
2. Least-busy placement. Each new user thread goes to the online CPU with
   `tss_ready` that has the fewest ready threads (or lowest busy share).
   Better balance, more code, needs a lock or atomic read of per-CPU
   counters.
3. Load balancer only (no placement rule). Keep new threads on CPU 0 and
   let the balancer move them later. Simpler placement, slower first run.

## Effect on Ozero-native execution

- Option 2 keeps the same Ozero-native model: threads, run queues, and
  TSS/IST per CPU. It only changes the pick rule. No Linux or Windows
  interface is imported.
- Windows compatibility stays independent. The compat layer can still pin
  or spread threads by its own rule later.

## Effect on independent Windows compatibility

None. The compat layer is not changed.

## Evidence needed before this becomes a decision

- Host unit test for the pick rule (least busy, tie-break by CPU id).
- QEMU/CI boot with `-smp 2` still printing `OZERO: ring3 thread on cpu=1`.
- No regression in `smp user churn` or the spawn test.

## Open question

Should "least busy" use run-queue depth or the busy share from
`o0_sched_cpu_usage`? Run-queue depth is cheaper and matches what the
balancer already reads. Busy share needs the per-CPU tick counters (P1).

## Decision

Option 2 is implemented: least-busy placement by ready-queue depth, with a
round-robin tie-break. The open question is resolved in favour of
run-queue depth (cheaper; matches what the load balancer reads). Host
scheduler tests pass (7/7). CI boot verification is still required before
claiming the marker.
