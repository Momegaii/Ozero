# CPU benchmark and cross-OS comparison

This directory holds the repeatable CPU benchmark used for Ozero and the
procedure for comparing Ozero with Windows 8.1 and Linux on the same virtual
hardware.

Nothing here changes Ozero's architecture. The comparison is a measurement
exercise: it takes a Linux guest, a Windows 8.1 guest and Ozero, runs the same
workload set in the same QEMU machine, and reports the numbers next to each
other with the limits of the method stated.

## What is measured

| Workload | Unit | What it does |
|---|---|---|
| `alu` | ops | dependent rotate/xor/add chain, one iteration is 4 operations |
| `mul` | ops | dependent 64-bit multiply/xor chain |
| `memcpy` | bytes | 64 KiB buffer copy, byte loop, compiler may vectorise |
| `memset` | bytes | 64 KiB buffer fill, byte loop |
| `pmm` | ops | allocate one page, touch it, free it |
| `mutex` | ops | uncontended lock/unlock pair |
| `yield` | ops | scheduler yield with no other runnable thread |
| `ctx` | ops | two threads yielding against each other on one CPU; caller yield calls per second |
| `thread` | ops | create and join one thread |
| `ipi` | ops | inter-processor round trip (Ozero), membarrier on Linux |
| `thread_start` | ns | time from thread-create API entry to the new thread's first instruction |

Every throughput workload runs for a fixed 20 ms wall-clock budget and
reports `ops_per_sec`. The budget makes the numbers independent of the host
speed, which is what allows a slow TCG guest and a fast native host to be
compared on the same scale.

Ozero prints:

```
OZERO: bench name=ctx unit=switches ops=14140 ns=20058590 ops_per_sec=704934
```

The Linux and Windows payloads print the same line without the `OZERO: `
prefix. One parser reads all three.

## Running the Ozero side

```sh
make iso
python3 tools/cpu-bench.py --runs 5 --smp 2 --cpu qemu64 \
    --out docs/comparison/results/ozero-bios-qemu64-smp2.json
```

The tool boots the ISO once per run, waits for `bench complete`, and stores the
median, minimum and maximum of each workload. Runs that do not reach the marker
are counted as incomplete and the tool exits non-zero; they are never folded
into the median.

The benchmark disables the load balancer for the measurement window
(`o0_sched_set_balancing(false)`) and puts both threads of the two-thread
workloads on the calling CPU. Without that, the balancer moves one of them to
an idle CPU and `ctx` measures nothing.

## Running the Linux side

Use the same QEMU machine, CPU model, memory size and CPU count. The payload is
a plain POSIX program with no dependencies:

```sh
cc -O2 -pthread -o host-bench tools/bench/host-bench.c
```

Copy it into the Linux guest (a minimal x86-64 image with a matching kernel),
then run it five times inside the guest and parse the output on the host:

```sh
for i in 1 2 3 4 5; do ./host-bench; done > linux.log
python3 tools/cpu-bench.py --parse linux.log --target linux \
    --out docs/comparison/results/linux-qemu64-smp2.json
```

`host-bench` uses `clock_gettime(CLOCK_MONOTONIC)` instead of the TSC and pins
its two-thread workloads to one CPU with `sched_setaffinity`. `ipi` uses
`membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)`, which is the closest
userspace analogue of a TLB shootdown; when the kernel does not support it the
workload prints `skipped=no_membarrier` and the comparison shows `-`.

## Running the Windows 8.1 side

The same workload set has to be rebuilt for Win32. The requirements are:

- one thread per online processor, started with `SetThreadAffinityMask` so the
  two-thread workloads share one logical processor;
- `QueryPerformanceCounter`/`QueryPerformanceFrequency` for the clock, and the
  same 20 ms budget per workload;
- `VirtualAlloc`/`VirtualFree` for `pmm`, `CreateThread`/`WaitForSingleObject`
  for `thread`, `CreateThread` entry timestamp for `thread_start`, `SwitchToThread`
  for `yield`, a critical section for `mutex`,
  `Sleep(0)` ping-pong for `ctx`, and `FlushProcessWriteBuffers` for `ipi`;
- the same `bench name=...` line format, written to a redirected stdout.

Windows 8.1 must run in the same QEMU machine as the other two targets
(`-machine q35 -smp N -m 512M`, same CPU model). Windows 8.1 needs an
IDE/SATA disk and a matching storage driver; the CPU results are only valid if
the guest is otherwise idle.

**Status: the Windows 8.1 numbers are not collected in this workspace.** No
Windows 8.1 image is available here, and the payload has not been built for
Win32 yet. Those cells are marked `not collected`. Do not read a Windows
comparison into this document until they are filled in.

## Comparing

```sh
python3 tools/bench-compare.py docs/comparison/results/ozero-...json \
    docs/comparison/results/linux-...json \
    docs/comparison/results/windows81-...json
```

The baseline is the first file. A workload missing from a candidate is printed
as `-`, never silently dropped.

## Matched-VM rules

1. Same QEMU version, `-machine q35`, `-cpu` model, `-smp` count and `-m` size
   for every target. Record them in the JSON `meta` block.
2. Same host, same load. Run the three targets back to back, not hours apart.
3. `-accel tcg` for all three. Do not compare a TCG guest with a KVM guest.
4. Report the median of at least five runs and the min/max spread. A single
   run is a sample, not a result.
5. State what is *not* comparable: a userspace program on Linux or Windows is
   not the same code as the Ozero kernel benchmark, and `pmm`, `mutex`, `ctx` and `ipi` measure different implementations of a similar idea.
   The honest reading is order of magnitude, not a scoreboard.

## What the numbers are used for

- A baseline for Ozero's own regressions: the same ISO, same machine, compare
  commit N with commit N+1.
- A sanity check on Ozero's scheduler and context-switch cost against mature
  kernels on identical virtual hardware.
- A way to see where Ozero is structurally slow (for example thread creation-to-first-instruction latency reported by
  `thread_start`) instead of guessing.

It is not a marketing comparison and it does not settle "which OS is faster".
