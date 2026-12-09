# Ozero handoff — current state

Single source of truth for "where are we now". Every claim here cites a commit on
`main`; `main` is the only branch of record.

## Wave 3 scheduler fix — reschedule kick on remote enqueue

**Status:** IMPLEMENTED — awaiting CI on `fix/wave3-smp-resched-kick`.

- **Defect.** `o0_sched_enqueue` pushed a thread onto a remote CPU's run queue
  without asking that CPU to look at it. A CPU halted in its idle loop only noticed
  the new thread at its next timer tick, and a CPU with no tick pending never
  noticed it. The wave3 stress test moves two workers between both CPUs once per
  iteration, so a worker could be left ready on a halted CPU; the main thread then
  blocked in `o0_thread_join` for the rest of the run.
- **Evidence.** `storage (virtio, smp=2)` in run 45805993581 and
  `boot (uefi, max, smp=2)` in run 45822308326 both stop right after
  `OZERO: smp user churn OK processes=16`, the statement before `smp_stop = 1` and
  the joins. The second cell attaches no virtio device, so the fault is not in the
  storage work. A worker that is still running sees `smp_stop` within microseconds
  and exits, so the worker that never returns is not running at all: it is ready
  and never scheduled.
- **Root cause (established from a QEMU state dump, not from theory).** The failing
  run 45835925274 leaves the AP spinning in the `o0_sched_ap_start` idle loop
  (`sti; hlt; take_next`), taking the timer 3160 times, with an **empty run queue**,
  while the boot thread waits in `o0_thread_join`. The worker is therefore in no run
  queue at all: it exited and its wake was dropped.
  `o0_thread_join` cleared its condition, published `join_waiter` and blocked with
  interrupts masked. Masking only excludes the local CPU, and the exiting worker runs
  on the *other* CPU, so `make_ready()` could observe the joiner in
  `O0_THREAD_RUNNING`, decide there was nothing to wake, and drop the wake for good.
- **Fix 1 — lost wakeup.** `exited` is published before the waiter is read, and a
  waiter that is not blocked yet gets a `join_wake` token instead of a queue entry.
  `o0_sched_block(O0_BLOCK_JOIN)` consumes the token and returns instead of sleeping.
  `join` re-tests `exited` after publishing the waiter, so an exit on either side of
  the publish is observed.
- **Fix 2 — reschedule kick.** `kick_cpu()` sets the target's `resched_pending` and
  sends `O0_LAPIC_IPI_VECTOR`, the same mechanism the migration path already used, so
  a thread made ready on another CPU runs now instead of at that CPU's next tick. It
  is skipped for the current CPU, for offline CPUs and before the scheduler starts.
- No test semantics changed: the stress test and its markers are untouched.
- **Tests.** `tests/sched_test.c` adds `remote enqueue requests a reschedule on the
  target CPU` (one IPI, correct APIC id and vector, pending flag on the target
  only, thread queued on the target), `enqueue for an offline CPU sends no IPI`, and
  `a join wake that arrives before the block is not lost` (token consumed, joiner
  stays runnable, nothing queued). All three fail against the previous code.
- **CI.** Pending. The failure is intermittent (two of the last three full runs), so
  a single green matrix run is weak evidence and the run is repeated.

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

## Open items

- Physical-hardware validation for all stages (never run, never claimed).
- Wave 4.4–4.7: partition discovery, crash consistency, VFS page cache.
- Real storage protocol driver (AHCI/NVMe) and observed green QEMU storage cells.
- Approved filesystem format and crash-consistency/recovery design (OzeroFS remains a proposal).
- Per-CPU TSS/IST before user threads leave the BSP.
- Stage 7–10: PE loader completion, Windows user-mode ABI, graphics compatibility, modern hardware expansion.
- QEMU `sendkey` does not generate observable PS/2 keyboard events; manual testing with `-usb -usbdevice keyboard -display sdl` required for full input acceptance.

## Rules that stay in force

- Evidence claims cite a commit on `main`.
- Host, QEMU/CI, Director-observed and physical evidence are reported separately.
- Anything unverifiable stays refused or quarantined, never assumed.