# Ozero handoff — current state

Single source of truth for "where are we now". Every claim here cites a commit on
`main`; `main` is the only branch of record.

## Line of record

Branch: `main`, synced with `origin/main` at `a478b385`.

| Commit | Description |
|--------|-------------|
| `e904fe7` | P0 baseline: boot timing, memory metrics, regression checks |
| `4f641e8` | P1: input acceptance — focus borders, cursor variants, window click routing |
| `49585b2` | P2: Stage 6 acceptance — focus border tests, off-screen fix |
| `173e0f3` | P1 fix: rect-based continuous focus border, 64-bit clipping |
| `a478b385` | Merge: P1 focus-border regression fix + P2 Stage 6 acceptance |

## What is in `main` and how it is evidenced

| Area | State | Evidence type |
|------|-------|---------------|
| Stage 1 boot path | implemented | QEMU BIOS + UEFI/OVMF markers in local QEMU boots |
| Stage 2 memory | implemented | build, host tests, QEMU boot |
| Stage 3 processes/threads/scheduler | implemented | host tests, QEMU BIOS boot |
| Stage 4 storage (RAM disk, O0FS draft) | implemented at substrate level | host tests, QEMU smoke |
| Wave 4.2–4.3 PCI storage (virtio-blk, AHCI, NVMe) | implemented and build-verified; no QEMU storage cell observed green | `make kernel` with `-Werror`, `tests/storage_encode_test.c`; host tests only |
| Stage 5 GPU software foundation | closed as software milestone; physical GPU deferred | host tests, QEMU PCI discovery markers |
| Stage 6.1–6.8 graphics/desktop | implemented, host-tested, wired into `kmain`; Phase 6.7 custom O0 desktop UI implemented | host tests; QEMU BIOS + UEFI boot verified; QMP screendump verification passed |
| Hardening Wave 1–3, 5.0, Q | implemented; Wave 1 and Wave 2 complete; Wave 3 implemented and emulator-verified locally | local QEMU matrix, host tests, `make test-sanitize` |

## Wave 1 — verification debt (complete locally)

- Stage 4 closing-fix regressions executed and passing (block 6/6, OzeroFS 10/10, also under ASan/UBSan).
- UEFI/OVMF boot verified. `tools/qemu-smoke.sh` supports `QEMU_FIRMWARE=uefi` and asserts `OZERO: firmware=UEFI` / `OZERO: firmware=BIOS`.
- Local QEMU matrix passes on BIOS and UEFI with `qemu64` and `Haswell-v1` at `-smp 1` (QEMU 8.2.2, 10.0.13, 10.1.0). Emulator evidence only; not physical.

## Wave 2 — single-CPU user mode (implemented and emulator-verified)

ADR 0007 accepted. Per-process page tables from the PMM, ring 3 with TSS/IST, syscall ABI,
usercopy, static ELF64 loader, negative tests, process churn. All four `{bios, uefi} ×
{qemu64, Haswell-v1}` cells pass locally on QEMU 10.0.13. No physical-hardware evidence.

## Wave 3 — SMP and memory hardening (implemented in source, emulator-verified)

AP bring-up through Limine MP handoff, xAPIC IPIs, page/range/full TLB shootdown, I/O APIC
routing, per-CPU runqueues with kernel-thread migration, LAPIC timers on every CPU, SMEP/SMAP,
kernel-stack randomization (KSR), aligned buddy PMM with coalescing checks, bootloader-memory
reclaim. User threads remain BSP-pinned until per-CPU TSS/IST exists. ADRs 0009, 0010, 0011
record the choices. No physical-hardware evidence.

## Wave 4 — storage and filesystem

- Wave 4.1 — PCI, MSI/MSI-X and DMA foundations: implemented. Capability-list parsing, BAR size from all-ones mask, MSI/MSI-X programming and LAPIC vector dispatch, DMA allocator with pinning, host tests. No device driver consumes it yet.
- Waves 4.2/4.3 — PCI storage drivers: implemented and build-verified. Legacy virtio-blk, AHCI (one port), NVMe (one admin plus one I/O queue pair with MSI-X entries). `make kernel` passes with `-Werror` and `tests/storage_encode_test.c` passes. No QEMU storage cell observed green — not evidence until a run is recorded.
- Waves 4.4–4.7 — not started: MBR/GPT partition discovery, crash consistency per ADR 0012, VFS with file descriptors and page cache.

## Wave 5 — platform services and security

- Wave 5.0 — capability handles, budgets and synchronous IPC: implemented and emulator-verified. Host test `tests/cap_test.c` passes under `make test` and `make test-sanitize`. Single-CPU and emulator-only.
- Remaining Wave 5 scope not started: IPC extensions, futex-style primitives, timers, signals; PCI/MSI-X device probe/remove; syscall-argument audit; `mmap` and `spawn` only after their own ADRs.

## Wave 6 — Quality engineering (not started)

Fuzzing, concurrency testing, deterministic replay, logging/backtraces, performance baselines.

## Wave 7 — Graphics (resumed)

Stage 6 is implemented and is not gated behind Wave 7. Stage 5 GPU hardware work
(Haswell engine MMIO, reset, interrupt) remains deferred until the Director authorizes
real-hardware testing. The software renderer remains the default path. No GPU hardware claim
is made; engine reset stays refused and the engine stays quarantined until a verified reset
sequence exists.

## P0 — restore a green `main` (in progress, 2026-12-09)

- **PR #18 diagnosis:** head `bceccbd`, based on `869b66f`, three commits. The
  diff is tracing only: 30 added lines of serial output in `syscall.c` around
  `handle_info`. It fixes nothing and does not include the boot regression it
  was chasing. `main` is already past its base; recommend closing it.
- **Fixes on `main`:** `abbd9d9` (remove the recursive per-CPU PMM cache that
  hung every boot right after `kernel heap ready`), `6b7cbfa` (handle test
  accepts memory-object sharing, ADR 0024), `9b062e9` (a lazy page counts as
  occupied, so a double map returns `O0_EEXIST`), `667d910` (handle and stress
  locks mask interrupts; per-CPU release/acquire slots replace the unbounded
  ring), `f710db4` (class-0 PMM spinlock, so two CPUs cannot hand out the same
  frame), `24f81cb` (a joiner keeps its claim until it takes the status, so a
  detached thread is not reaped under it).
- **Host evidence on `24f81cb`:** `make kernel` exit 0, `make test` exit 0,
  `make test-sanitize` exit 0 (no ASan/UBSan report).
- **CI on `24f81cb`:** run 48259276637, 13/18 jobs success. Green: 10 of 12
  boot cells, `storage (ahci, smp=2)`, `host-sanitizers` and `publish-evidence`.
  Failed: `boot (bios, qemu64, smp=2)`, `boot (bios, Haswell-v1, smp=2)`,
  `storage (virtio, smp=2)`, `storage (nvme, smp=2)` and `lock-order-boot`.
  `publish-evidence` pushed the serial logs to `ci-evidence`.
- **What the logs show:** the handle negative test now reaches status 0 and
  the lock-order panic is gone. The remaining failures all stop right after
  `OZERO: smp concurrency stress start online=2` with a fatal kernel page fault
  (`rip=0x0`, `cs=0x8`) or a write to a kernel text address. That is the SMP
  stress test added in `869b66f`; it has never been green. No storage driver
  marker is reached in the two failing storage cells.
- **Attempt on `5520d4f` (reverted at `e2086c8`):** deferred the migrate
  handoff until after the old CPU left the thread, and unlinked freed threads
  from run queues. CI run 48310460664 fell to 11/18: the fatal fault moved
  into the wave3 churn/IPC phase, where both CPUs fault at `rip=0`/`rip=1`,
  and `lock-order-boot` and `storage (ahci, smp=2)` regressed. The change was
  reverted; it did not fix the stress fault, and the root cause is still
  unknown.
- **Attempt on `5520d4f` (reverted at `e2086c8`):** deferred the migrate
  handoff until after the old CPU left the thread, and unlinked freed threads
  from run queues. CI run 48310460664 fell to 11/18: the fatal fault moved
  into the wave3 churn/IPC phase, where both CPUs fault at `rip=0`/`rip=1`,
  and `lock-order-boot` and `storage (ahci, smp=2)` regressed. The change was
  reverted; it did not fix the stress fault, and the root cause is still
  unknown.
- **Fix on `2b18a45` (17/18): `retire` before a thread enters a run queue.**
  Two faults are removed. First, `o0_sched_yield()` made the running thread
  READY and put it in a run queue while it still executed, so another CPU
  could pick it and run the same kernel stack twice. The CPU now records the
  leaving thread in a small per-CPU deferred ring (push with interrupts off,
  pop masked); the thread that starts on that CPU publishes it, and only that
  thread queues it. Second, `o0_thread_join()` freed an exited thread's kernel
  stack before that thread had switched away, so the PMM could hand the pages
  to another owner under a live thread. A thread now carries `off_cpu`, set by
  the publisher as its last write to the thread; join and the detached reaper
  wait for it before they free anything.
- **CI on `3247e4c`:** run 48327347606, 17/18 jobs success. The only failure is
  `boot (bios, qemu64, smp=2)`, which also failed at the 13/18 baseline. Its
  log showed a `#GP` (`vector=13 error=0`) in the scheduler path with
  `cpu=0 thread=usertest id=3` after the desktop booted, so one cell still had
  a fault. Every other boot cell, both `smp=1` and `smp=2`, passed.
- **CI on `2b18a45`:** run 48331429389, 17/18 again. The same cell failed in
  its build step (not a boot), while sixteen other jobs built the same tree,
  so that failure is treated as infrastructure, not as code evidence.
- **Green `main` on `24c3cbc`:** run 48497105549, **18/18 jobs success**, all
  twelve boot cells (`bios`/`uefi` × `qemu64`/`Haswell-v1`/`max` × `smp=1`/`smp=2`),
  `lock-order-boot`, the three `smp=2` storage cells and `host-sanitizers`.
  The serial log of `boot (bios, qemu64, smp=2)` now reaches
  `smp concurrency stress complete` and `wave3 self-test complete` with zero
  `EXCEPTION` lines, so the 2-CPU stress fault is closed by evidence from that
  run. `24c3cbc` also adds a fault-time report of the scheduler symbol
  addresses and the current thread state; it prints only after a fatal fault.
- **Host evidence:** `make kernel` exit 0 and `make test` exit 0 on `24c3cbc`
  (scheduler unit tests 6/6).
- **Not claimed:** no cell above is called verified beyond the job
  conclusions and the serial logs named here. No physical hardware was run;
  all of it is QEMU evidence. The fault is closed for the tested cells only,
  and the retire/off-CPU change is new code that deserves a later stress pass
  on real Core 2 hardware.

## P1 — CPU usage accounting (implemented, host-tested)

Reference: `docs/research/cpu-hardware-windows81-and-linux.md` sections 4 and 6,
items 1 and 2. Windows 8.1 derives per-processor usage from the idle thread's
time on that processor; Ozero now uses the same rule, with no Windows interface
imported.

- Each CPU counts its own scheduler ticks (`cpu_total_ticks`) and how many of
them ran while that CPU's idle thread was current (`cpu_idle_ticks`). The CPU
that takes the tick is the only writer, so there is no cross-CPU lock; readers
use atomic loads.
- `o0_sched_cpu_usage(cpu, &usage)` returns total ticks, idle ticks, busy share
in 1/1000 units, the run-queue depth and the online flag for one CPU.
- `o0_sched_report_cpu_usage()` prints one `OZERO: cpu usage ...` line per CPU
slot after the stage demos and before the scheduler starts.
- Idle halting was already present: `o0_cpu_idle()` and the AP idle loop both
run `sti; hlt`, so an idle CPU sleeps until the LAPIC timer interrupts it.
- Host evidence: `make test` scheduler unit test checks the counters and the
out-of-range rejection. No boot or QEMU evidence is recorded yet for the new
serial lines.

## P2 — Ring-3 threads on every CPU (implemented, host-tested)

Windows 8.1 spreads a process's threads across processors. Ozero now does the
same once a CPU has its own TSS/IST (`tss_ready`, ADR 0015).

- `o0_sched_place_new()` gives each new user thread the online CPU whose
  TSS/IST is installed and whose ready queue is the shortest; a cursor breaks
  ties in round-robin order (ADR 0025). Kernel threads still start on CPU 0.
- `o0_thread_create()` uses it, so a spawned process no longer starts pinned to
  the boot processor.
- The periodic load balancer may move a user thread too, but only to a CPU with
  `tss_ready` set. `o0_sched_migrate()` to a CPU without one returns `O0_EBUSY`
  (ADR 0015 test plan item 6).
- `OZERO: ring3 thread on cpu=N` prints once per CPU slot when a ring-3 thread
  actually starts there.
- Host evidence: `make test` checks the least-busy pick, the round-robin
  tie-break, the CPU-0 fallback and the `O0_EBUSY` refusal.
- Boot evidence: CI run 48549929604 on `bca2b92` is green. All six `-smp 2`
  cells (BIOS and UEFI, qemu64, Haswell-v1 and max CPUs) print
  `OZERO: ring3 thread on cpu=0` and `OZERO: ring3 thread on cpu=1`, and still
  pass the TLB shootdown, `smp scheduling`, `smp user churn` and stress checks.
  The `-smp 1` cells print only `cpu=0`.
- **Open fault seen again:** run 48551872137 (docs only, on `0ce45ce`) is red.
  One cell stopped in `Install build and emulator dependencies` (infrastructure).
  Cell `boot (bios, max, smp=2)` failed in its build step: `framebuffer-check`
  booted a 1-CPU guest and hit
  `EXCEPTION vector=13 error=0 rip=0xffffffff800073d0 ... cpu=0 thread=usertest id=3`.
  The fault bytes place `rip` in `o0_sched_publish_deferred` at the loop head that
  reads `dequeued_tail` (base register plus `0xffffffff8008ae5c`, this build's
  `runqueues[0] + 0x5c`). The same signature appears in runs 48324066887,
  48327347606 and 48493907566, all before the placement change, so it is a
  long-standing intermittent fault and not caused by the user-thread spread.
  It is not fixed yet; it needs a focused pass with the register value at the
  fault and a kernel build that can be symbolized from the CI log.
- **Fix on `main` after that run: one lock for the thread and process tables.**
  `o0_thread_alloc_slot()` and the process-table scan were plain array walks
  with no lock, and `next_thread_id`, `next_pid` and `proc->thread_count` were
  unsynchronized. That was safe only while ring-3 threads ran on one CPU. Now a
  ring-3 thread on CPU 1 can create threads and processes at the same time as
  CPU 0, so two CPUs could take the same slot and run two threads on one kernel
  stack. `kernel/src/thread.c` now scans and claims a slot, takes the next id
  and changes `thread_count` under one interrupt-safe spinlock, and the slot is
  reset under the same lock. Run 48555984302 showed the effect without the fix:
  `PANIC: spawner did not exit with status 0` in the `nvme` and `virtio`
  storage cells, and the lock-order cell stopped after `ipc client`.
- **Second fix: the budget counter is atomic.** `kernel/src/budget.c` changed
  `used` with plain read-modify-write, and a budget is charged from both CPUs
  once ring-3 threads run on both. A lost update inflates `used`, so a later
  `o0_budget_charge()` fails with `O0_ENOMEM`; the spawner then exits 1. Run
  48559244422 still showed `PANIC: spawner did not exit with status 0` in
  `storage (ahci, smp=2)` (17/18 jobs). `charge`, `uncharge`, `split` and the
  snapshot now use compare-exchange on `used`. This failure never appears in
  the evidence before the placement change, so it is treated as a regression.
- **Green `main` on `4061b72`:** CI run 48563555079, **18/18 jobs success**.
  All six `-smp 2` cells print `OZERO: ring3 thread on cpu=0` and
  `OZERO: ring3 thread on cpu=1`, `OZERO: spawn syscall OK`, and
  `OZERO: wave3 done spawner status=0`. The `spawn failed at=` line that also
  appears is the expected negative test with a forged image handle
  (`st=0x3`, `O0_EINVAL`). Host: `make kernel` exit 0, `make test` exit 0.
- **Spawn fix after run 48564727172:** that run failed in
  `boot (bios, Haswell-v1, smp=2)` with the new diagnostic line
  `OZERO: spawn failed at=image-handle st=0x3` (`O0_EINVAL`) and
  `wave3 done spawner status=1`. Cause: `spawn_finish()` created the child
  thread first and installed its grant handles after, relying on local
  interrupts off. That is enough only when the child runs on the same CPU; a
  child placed on CPU 1 could run before its handles existed. `kernel/src/user.c`
  now installs the grants first and creates the thread last.
- **Green `main` on `8162d1a`:** CI run 48567456319, **18/18 jobs success**.
  All six `-smp 2` cells print `ring3 thread on cpu=0`, `ring3 thread on cpu=1`,
  `spawn syscall OK`, `wave3 done spawner status=0`, and have no `EXCEPTION`
  line. This run covers the table lock, the atomic budget and the spawn order.
- **Boot evidence for load-aware placement (ADR 0025):** run 48608018156 on
  `d4b5ed4` has 17 of 18 jobs green. Nine multi-CPU cells print
  `OZERO: ring3 thread on cpu=1` with no `EXCEPTION` line: the six
  `bios`/`uefi` × `qemu64`/`Haswell-v1`/`max` `-smp 2` cells, and the three
  `-smp 2` storage cells. All `-smp 1` cells print `cpu=0` only. The only red
  job is `lock-order-boot`, from the open fault below.
- **Red run 48969594924 on `2b3a187` (docs only) had two red cells.**
  `boot (uefi, max, smp=2)` reached every milestone, but its serial log held a
  torn line: `OZERO: spawn failed at=image-OZEhandleRO: wave3 st= done
  0x0000000000000003spawner status=`. The required marker
  `OZERO: wave3 done spawner status=0` was therefore not in the log as a whole
  line. CPU 0 and CPU 1 wrote single characters straight to COM1 with no lock,
  so two lines could mix. `kernel/src/serial.c` now keeps one line buffer per
  CPU and writes the line to the port in one locked burst when its newline
  arrives; `o0_serial_flush()` writes a pending partial line (called before a
  halt). Host: `make kernel` exit 0, `make test` exit 0. Boot proof: CI run
  48980400977 on `104aa63` is **18/18 jobs success**. None of the 16 boot logs
  has a line with two `OZERO:` prefixes, every cell prints
  `OZERO: wave3 done spawner status=0` as one line, the eight `-smp 2` cells
  print `OZERO: ring3 thread on cpu=1`, and no log has an `EXCEPTION` line.
  The second red cell was `boot (bios, Haswell-v1, smp=1)`, which hit the open
  `#GP` below. Both cells are intermittent.
- **CPU gaps closed on `466e0d8`:** the boot processor reads CPUID topology
  (leaf 0xB, else leaf 4, else leaf 1), records threads per core and cores per
  package, and the new-thread tie-break prefers a different core from the
  previous placement. Every thread counts the ticks it was current;
  `o0_thread_cpu_ticks()` reads one thread and `o0_thread_report_cpu_usage()`
  prints `OZERO: thread usage id=... cpu=... ticks=...`. The boot matrix adds
  `-smp 4` and requires a ring-3 thread on CPU 1, 2 and 3 in those cells. A
  failing boot cell now writes `addr2line` and `objdump` output for the fault
  `rip` into the published evidence. Host: `make kernel` exit 0, `make test`
  exit 0. Boot: CI run 48985897950 on `466e0d8` is **24/24 jobs success**; all
  six `-smp 4` cells print `ring3 thread on cpu=1`, `cpu=2` and `cpu=3`, all 18
  boot cells print `OZERO: cpu topology` and `OZERO: thread usage`, and no boot
  log has an `EXCEPTION` line in that run. `-smp 4` is emulator evidence only.
- **Still open:** C-states and P-states need an ACPI `_CST`/`_PSS` reader,
  which Ozero does not have. A CPUID-only guess is unsafe, so idle stays
  `sti; hlt` and no frequency control is attempted. Physical hardware is still
  untested; `-smp 4` proves CPU 2 and CPU 3 only in QEMU.
- **Red run 48987171634 on `7ffa9e8` (docs only, 20/24 jobs).** The code is
  identical to green run 48985897950, so these are intermittent races, not a
  result of the docs commit. Red cells: `boot (bios, Haswell-v1, smp=2)` has no
  serial log at all (the job failed before the boot step), `boot (bios, qemu64,
  smp=2)` stops after `ipc client`, `boot (uefi, qemu64, smp=2)` hits the fault
  below, and `boot (uefi, Haswell-v1, smp=4)` panics with
  `PANIC: wave3 detached child did not exit` after `wave3 done spawner status=0`.
  That last panic is a new open item: `wave3_wait_threads()` gives a detached
  child 3 seconds of ticks to be reaped, and the child did not exit in that
  window on a 4-CPU boot. Cause is not known; the deadline was not changed.
- **Fault evidence from run 48987171634:** the new symbolization step worked.
  `boot (uefi, qemu64, smp=2)` reported
  `EXCEPTION vector=14 ... rip=0xffffffff800077f7 cr2=0x6 ... r12=0xffffffff8008c27c
  r13=0x6`, and the published `addr2line`/`objdump` names
  `o0_sched_publish_deferred+0x67` with the instruction `mov edx,DWORD PTR [r13+0x0]`.
  So the fault is a read of address 6, and `r13` holds 6 where the code expects a
  run-queue field address. That is the first fault report that names the
  instruction and a concrete bad address. It still does not name the write that
  puts 6 in `r13`; that is the next step, now possible from the published
  disassembly.
- **Still open:** the intermittent `#GP` in `o0_sched_publish_deferred` is not
  fixed. It did not appear in runs 48563555079 or 48567456319, but it appeared
  in 5 runs now, so treat it as live until a long stress pass is clean. Run
  48608018156 hit it in `lock-order-boot` with
  `EXCEPTION vector=13 error=0x0 rip=0xffffffff80007590 ... cpu=0
  thread=usertest id=3 state=2`. The register dump places `r12` at
  `0xffffffff8008ae5c`, which is `runqueues[0] + 0x5c`, the `deferred_tail`
  field, and `r13=0x6`. A plain aligned read of that kernel field cannot raise
  `#GP(0)`, so the saved `rip` may belong to the interrupted instruction, not to
  a bad address. The fault frame sits at   `rsp=0xffff80001ff96740`, while the
  reported current thread's kernel stack top is `0xffff900013c0f000`; the frame
  is therefore on another stack. The next step is a check of `TSS.RSP0` and the
  kernel stack in use at the fault, not another placement change.
  Run 48969594924 hit the same fault in `boot (bios, Haswell-v1, smp=1)`, so it
  is not a second-CPU fault. QEMU's own exception dump for the 48608018156 case
  adds three facts: `CR2=0`, so no page fault came first; `RCX=0xc0000101` and
  `RDX=0xffffffff800db8a0` (the GS base), so the last code before the fault read
  the per-CPU block; and the bytes around `rip` print
  `41 8b 45 5c` (`mov eax,[r13+0x5c]`) with `r13=6`, a canonical low address.
  A plain read of that address cannot raise `#GP(0)`, so the saved register set
  and the saved `rip` still do not describe one instruction. Every occurrence
  prints the same registers, including `r13=0x6`, which points to a repeatable
  state and not to random corruption. It needs the CI kernel image written out
  so the fault can be symbolized against the exact build.

## P0 — scheduler fault stack diagnostics (in progress)

- Current investigation base: `main` at `34d1fe6`. The last recorded matrix
  run `48988197726` is green, but the prior red run `48987171634` records an
  intermittent fault in `o0_sched_publish_deferred`; a green run does not close
  an intermittent failure.
- **Diagnostic correction:** the exception handler's former `rsp` field was
  sampled inside the C exception dispatcher. It was not the interrupted
  thread's original RSP, so comparing it directly with a thread stack top was
  invalid.
- The P0 diagnostic branch reports the exception-frame address, reconstructed
  interrupted RSP from the 160-byte software/exception frame. For a same-CPL,
  non-IST exception, the end of that frame is the interrupted RSP. For a ring-3
  transition or an IST stack switch, the CPU-saved old RSP is read from the
  first qword after that frame; it is not derived by adding the RSP/SS pair
  size. The configured IST vectors are #DF (8), NMI (2), and machine check
  (18). The report also includes active CPU's in-memory TSS.RSP0, kernel GS
  base, TR selector, and current thread's kernel-stack bounds, plus the
  stack-range comparison.
- This is **diagnostic instrumentation only**. It does not change scheduler
  ownership, deferred publication, migration, or thread reclamation, and it
  does not claim to fix the fault.
- **Acceptance still required:** CI build, host tests, ASan/UBSan, lock-order
  boot, and the full BIOS/UEFI × CPU-model × SMP matrix must run on this branch.
  If a fault recurs, compare interrupted RSP, TSS.RSP0, GS base, TR, and thread
  stack bounds from the same exception before changing scheduler behavior.

## Open items

- Physical-hardware validation for all stages (never run, never claimed).
- Wave 4.4–4.7: partition discovery, crash consistency, VFS page cache.
- Real storage protocol driver (AHCI/NVMe) and observed green QEMU storage cells.
- Approved filesystem format and crash-consistency/recovery design (OzeroFS remains a proposal).
- More than 2 CPUs: the `-smp 2` cells prove CPU 1, not CPU 2 or 3. Physical
  Core 2 Quad hardware is still unproven.
- Stage 7–10: PE loader completion, Windows user-mode ABI, graphics compatibility, modern hardware expansion.
- CPU reference comparison. `docs/research/cpu-hardware-windows81-and-linux.md`
  now records the state of every CPU item against the Windows 8.1 reference
  (done, beyond, gap), and ADR 0025 is Accepted: load-aware placement of new
  ring-3 threads (least busy online CPU with `tss_ready`) instead of pure round
  robin. CPUID topology, per-thread CPU time and a `-smp 4` boot are done. The
  remaining CPU items are C-states and P-states, which need an ACPI
  `_CST`/`_PSS` reader, cache-sharing masks, and physical hardware.
- QEMU `sendkey` does not generate observable PS/2 keyboard events; manual testing with `-usb -usbdevice keyboard -display sdl` required for full input acceptance.

## Rules that stay in force

- Evidence claims cite a commit on `main`.
- Host, QEMU/CI, Director-observed and physical evidence are reported separately.
- Anything unverifiable stays refused or quarantined, never assumed.