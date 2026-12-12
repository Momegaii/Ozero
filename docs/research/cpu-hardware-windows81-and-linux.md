# CPU hardware handling: Windows 8.1 and Linux as references

Status: **Reference.** The research is complete. It is not a design decision: ADR 0025
records the CPU placement decision. No hardware validation exists for any boot claim.
Last updated: 2026-12-12
Scope: how Windows 8.1 and Linux bring up, schedule, power-manage and account for
x86 CPU hardware, and what Ozero can learn from each for Intel Core 2 Duo/Quad-era
machines.

This document is a reference, not a blueprint. Per `AGENTS.md`, neither Windows nor Linux
defines Ozero's architecture. Windows compatibility is a separate long-term layer; Linux is a
source of trade-offs only. Each item below is tagged:

- **[doc]** stated by a vendor or kernel document;
- **[impl]** implementation knowledge from reverse engineering or source reading, not a
  public specification;
- **[unknown]** not verified.

## 1. Boot-time CPU bring-up

| Step | Windows 8.1 | Linux |
|---|---|---|
| Processor description | ACPI MADT; the boot processor must be listed first and processors are initialised in MADT order **[doc]** | ACPI MADT, or the legacy Intel MPS table on boards without usable ACPI (`CONFIG_X86_MPPARSE`) **[doc]** |
| MPS fallback | None. From Windows 8 the only x86 HAL is the ACPI multiprocessor HAL; MPS HALs ended with the NT 5.x line **[impl]** | Supported for old SMP boards; ACPI overrides it when present **[doc]** |
| Waking an AP | Firmware leaves only the BSP running; the HAL builds real-mode/protected-mode/long-mode stubs and sends INIT, INIT-deassert, SIPI, SIPI **[impl]** — Microsoft does not document the sequence | `native_kick_ap()` uses a driver-specific wakeup when one exists, else `wakeup_secondary_cpu_via_init()`: INIT, then two SIPIs when the local APIC is integrated (Pentium erratum 3AP workaround) **[doc/impl]** |
| AP entry | AP lands in the kernel start-up path and joins the scheduler **[impl]** | Real-mode trampoline → `secondary_startup_64` → `smp_callin()`: APIC setup, CPU identification, sibling map, `notify_cpu_starting()`, then the idle loop **[doc]** |
| CPU count source for hotplug | Not applicable in the same form; processor groups are fixed at boot | MADT entries with the Enabled bit clear describe CPUs that may appear later (`additional_cpus=`) **[doc]** |
| Hotplug | Not a supported end-user feature on 8.1 client | `cpu_online_mask` set in `__cpu_up()`, cleared in `__cpu_disable()`; `maxcpus=`, `nr_cpus=`, `/sys/devices/system/cpu/cpuN/online` **[doc]** |

What matters for Ozero: Limine already hands over the AP list. Ozero does not issue
INIT-SIPI-SIPI itself. That is a boot-protocol difference, not a scheduler difference.

## 2. Scheduler model

**Windows 8.1**

- Ready queues: starting with Windows 8, a **shared ready queue per processor group**, with
  per-CPU queues kept for affinity-constrained threads. The implementation caps a group at
  four logical processors. One queue per priority level (32 levels) plus a ready-summary
  bitmask. **[impl]** (Windows Internals, not Microsoft Learn)
- 32 priority levels, preemptive: the highest-priority ready thread runs; equals round-robin.
  Priority boosts on wake, decay at quantum end, starvation boosts. **[doc]**
- Affinity is a hard mask; the **ideal processor** is only a preference. Windows spreads a
  process's threads round-robin across processors. **[doc]**
- When no thread is ready, the processor runs its idle thread (priority 0) and the power
  manager picks a C-state. **[impl]**

**Linux**

- One run queue per CPU. The fair class keeps tasks in a time-ordered tree keyed on virtual
  runtime: CFS historically, **EEVDF since 6.6** (eligibility by lag, pick earliest virtual
  deadline). **[doc]**
- Load balancing walks a hierarchy of scheduling domains (SMT → MC/SMP → NUMA), triggered from
  the tick, then runs in a softirq. Groups are compared as units. **[doc]**
- Tickless operation: `NO_HZ_IDLE` stops the tick on idle CPUs; `NO_HZ_FULL` also stops it
  when one task runs. **[doc]**

Ozero today: per-CPU run queues, weighted fair queuing by virtual runtime, migration IPI, and
a load-balance pass every 10 ticks from the BSP only. That is closer to Linux's per-CPU model
than to the Windows 8 shared-group queue. Windows' shared queue exists to make cross-CPU
selection cheap on 4–64 LP groups; Ozero's `O0_MAX_CPUS` is 4, so the simpler per-CPU design
stays reasonable. New user threads go to the online CPU with an installed per-CPU TSS/IST
and the fewest ready threads; a cursor breaks ties (ADR 0025). That is the Windows spreading
rule with a load-aware pick, so it goes beyond the 8.1 round robin, without Windows' shared
queue. The load balancer may move a ready user thread later, but only to a CPU with
`tss_ready` set. The missing piece is topology awareness (SMT siblings, shared caches) that
both systems have and Ozero does not.

## 3. Idle and power management

**Windows 8.1**

- The power manager (PPM) chooses C-states for idle and P-states through the processor driver,
  on a periodic check (30 ms default, 15 ms minimum). C0 = active; higher C-states save more
  power and cost more exit latency. **[doc]**
- HWP (hardware-controlled P-states) is off by default; it became the default on Broadwell+
  with Windows Server 2016 / Windows 10. 8.1 can drive HWP on capable CPUs through
  `intelppm.sys` (Skylake resume hotfix). Core 2 has no HWP at all. **[doc]**
- PoFx component F-states save idle power in 8/8.1; variable performance states arrived in
  Windows 10. **[doc]**
- Modern Standby (S0ix) is a Windows 10 feature; 8.1 does not support it. **[doc]**

**Linux**

- `cpuidle` models idle states with target residency and exit latency; governors are `menu`,
  `TEO`, `ladder`, `haltpoll`. The driver is chosen at boot. **[doc]**
- `intel_idle` supports Nehalem and later only; **Core 2 uses `acpi_idle`**, driven by ACPI
  `_CST`. TSC may be marked unstable because it stops in deep C-states. **[doc]**
- P-states: `cpufreq` governors (`schedutil` uses scheduler PELT signals; `ondemand` samples
  non-idle time); `intel_pstate` is a separate driver with active/passive modes. Core 2-era
  machines use ACPI P-state control, not `intel_pstate` active mode. **[doc]**
- Tickless idle removes the periodic tick on idle CPUs. **[doc]**

Ozero today: no C-states, no P-states, no tickless idle. The LAPIC timer runs at a fixed
100 Hz on every CPU, and idle threads spin in `o0_cpu_idle()`. On a Core 2 Duo/Quad this costs
power and heat but does not break correctness. Both reference systems treat "halt when idle"
as the first power win; frequency scaling comes later.

## 4. CPU usage accounting

**Windows 8.1**

- `GetSystemTimes` returns idle, kernel and user time summed over all processors. Kernel time
  **includes idle time**, so busy = (kernel + user − idle) / (kernel + user). **[doc]**
- `NtQuerySystemInformation(SystemProcessorPerformanceInformation)` returns one record per
  processor with idle, kernel and user time in 100 ns units. The values come from per-processor
  control-block fields; idle time is the accumulated kernel time of that CPU's idle thread, and
  resolution is one tick, not true 100 ns. **[impl]**
- Starting with Windows 8, Task Manager and Performance Monitor show `% Processor Utility`,
  which is normalised by P-state/Turbo and can exceed 100%. This is why 8.1 Task Manager
  numbers disagree with `GetSystemTimes` arithmetic on Turbo CPUs. **[doc]**

**Linux**

- `/proc/stat` reports `user`, `nice`, `system`, `idle`, `iowait`, `irq`, `softirq`, `steal`,
  `guest`, `guest_nice` in USER_HZ units; the first `cpu` line is the sum of `cpuN`. **[doc]**
- Tick sampling is approximate: the kernel records the state that was running when the tick
  fired; states can change several times between ticks. **[doc]**
- With `NO_HZ`, idle time is measured by accounting, not sampling:
  `get_cpu_idle_time_us()` returns cumulative idle microseconds from per-CPU tick state and
  `-1` when NO_HZ is off. `/proc/stat` falls back to the tick counter then. **[doc]**
- `iowait` on SMP is explicitly called unreliable in the kernel documentation. **[doc]**
- Cgroup v1 `cpuacct` (`usage`, `stat`) and v2 `cpu.stat` (`usage_usec`, `user_usec`,
  `system_usec`) add per-group accounting. **[doc]**

Ozero today: per-CPU total and idle tick counters (`cpu_total_ticks`,
`cpu_idle_ticks` in `kernel/src/sched.c`) with `o0_sched_cpu_usage()` and
`o0_sched_report_cpu_usage()`, plus `sti; hlt` in the idle paths. These are
implemented (P1, 2026-12-11). There is still no per-thread CPU time. Both
reference systems derive usage from per-CPU idle accounting, which is the
smallest useful addition, and Ozero now uses that rule:

1. per-CPU total ticks and idle ticks, incremented in the timer handler on the CPU that owns
   the tick (no cross-CPU lock needed);
2. idle = the current thread is that CPU's idle thread;
3. usage = (total − idle) / total, sampled on read.

This is the same principle as `GetSystemTimes` and `/proc/stat`, without importing either
interface.

## 5. Old Intel Core 2 Duo/Quad specifics

| Topic | Windows 8.1 | Linux | Ozero today |
|---|---|---|---|
| Logical processors | 64-bit editions use processor groups of up to 64 LPs; a Core 2 Duo/Quad has 2–4, far below any limit. Client socket limits are licensing, not kernel. **[doc]** | `NR_CPUS` 64 by default on x86-64, up to 512. **[doc]** | `O0_MAX_CPUS` = 4. Enough for Duo/Quad; Extreme/Server parts with more cores would be capped. |
| x2APIC | Not required. Core 2 has no x2APIC; the HAL selects xAPIC at run time. **[impl]** | `CONFIG_X86_X2APIC=y` is harmless; kernels fall back to xAPIC on hardware without it. **[doc]** | xAPIC MMIO only. Correct for Core 2. |
| Minimum CPU features | x64: PAE, NX/XD (enabled in firmware), SSE2, CMPXCHG16B, PrefetchW, LAHF/SAHF. **[doc]** | SSE2 baseline on x86-64; NX optional but used when present. | Ozero requires long mode and SSE2 (compiler baseline); SMEP/SMAP are enabled only when CPUID reports them. |
| Idle driver | ACPI `_CST` through the processor driver; no HWP. **[doc]** | `acpi_idle`, not `intel_idle`. **[doc]** | LAPIC timer tick + spin/halt; no C-state entry. |
| TSC | Used for timing where the platform is trustworthy; not the scheduler clock. **[impl]** | TSC can be marked unstable when it stops in idle; the scheduler does not depend on it. **[doc]** | No TSC use. PIT-calibrated LAPIC timer. Good for old hardware. |
| AP bring-up | HAL INIT-SIPI-SIPI. **[impl]** | INIT-SIPI-SIPI, two SIPIs on integrated APIC. **[doc]** | Limine releases APs; Ozero does not send INIT/SIPI. |

Conclusion for hardware support: the Core 2 family is not a special case for either reference
system, and it is not a special case for Ozero's current feature choices. The gaps are usage
visibility and power, not compatibility.

## 6. Ozero's position against this reference

Ordered by cost and by fit with the current tree. Each item records its state
on `main` after commit `466e0d8` (2026-12-12). Only ADR 0025 and its amendment
are decisions; the other items are still proposals.

1. **Per-CPU busy/idle tick accounting. [done, P1]** Two counters per CPU, updated in
   `o0_sched_tick()` by the owning CPU, read with atomics. Gives per-CPU usage for the status
   path and for a future debug syscall. Low risk, no ABI change, no new hardware assumption.
   Host-tested (`tests/sched_test.c`). The serial report exists; no boot log has been read
   for the new lines yet.
2. **Halt in the idle loop. [done]** `hlt` runs in `o0_cpu_idle()` and in the AP idle loop.
   Both reference systems do this first.
3. **Topology from CPUID. [done]** The boot processor reads leaf 0xB, then leaf 4,
   then leaf 1, and records threads per core, cores per package and the package and
   core of every CPU slot. `OZERO: cpu topology` prints one line per online CPU.
   `o0_cpu_share_core()` tells an SMT sibling from a separate core. The new-thread
   placement uses it as a tie-break, so two threads do not share a core while
   another core is idle (ADR 0025 amendment). Cache-sharing masks are not recorded
   yet; leaf 4 gives cache size and level, not a sharing mask usable by the
   balancer.
4. **Per-CPU TSS/IST (ADR 0015). [done, P2]** This is the real "use all
   cores" step for a Core 2 Quad. User threads are placed across CPUs. CI run 48608018156
   on `d4b5ed4` shows `OZERO: ring3 thread on cpu=1` in every `-smp 2` cell, with the
   concurrency stress complete and no exception.
5. **Per-thread CPU time. [done]** Each thread counts the scheduler ticks it was
   current, written only by the CPU that took the tick. `o0_thread_cpu_ticks()`
   reads one thread and `OZERO: thread usage` prints every thread with time. This
   is the Ozero-native form of `GetThreadTimes`; no Windows call is imported.
6. **ACPI `_CST`-driven C-states. [open]** Blocked on an ACPI AML path: the
   `_CST` package names the C-state type, latency and MWAIT hint, and the OS must
   not enter a state that ACPI did not offer. Ozero has no AML namespace walker, so
   a CPUID-only MWAIT guess would be unsafe and is not used. Low-power idle stays
   `sti; hlt` until that path exists.
7. **P-states. [open]** Blocked on the same AML path: `_PSS` gives the supported
   states and `_PCT` the control register. Writing `IA32_PERF_CTL` without that
   table would be a guess. No frequency scaling is claimed or attempted.
8. **Do not import** Linux's `/proc/stat` layout, Windows' `GetSystemTimes` interface or their
   scheduler structures. Ozero should expose its own accounting interface; the compatibility
   layers, when they exist, translate. **[rule, kept]**

## 7. Comparison summary: Windows 8.1 and Ozero today

State of Ozero at commit `466e0d8` (2026-12-12). "Equal" means Ozero does the
same job by its own design. "Beyond" means Ozero adds a rule the reference does
not have. "Gap" means Ozero has no equivalent yet.

| Area | Windows 8.1 | Ozero | State |
|---|---|---|---|
| AP wake | HAL sends INIT-SIPI-SIPI | Limine hands over the APs; Ozero does not send INIT or SIPI | equal in effect, different boot protocol |
| Per-CPU state | Per-processor control block and TSS | Per-CPU GDT image, TSS, IST stacks, `o0_cpu_local` | equal |
| Ready queues | Shared queue per processor group, per-CPU for pinned threads | One run queue per CPU, weighted fair queuing by virtual runtime | equal by design (Ozero has at most 4 CPUs) |
| Which CPU takes a new thread | Round robin over processors | Least busy ready queue, round-robin tie-break | **beyond** |
| Migration | Balancer pulls work | Balance pass every 10 ticks from the BSP; `O0_EBUSY` when the target has no TSS/IST | equal in intent, simpler rule |
| Idle | C-states through the power manager | `sti; hlt` on every CPU | gap (power) |
| Frequency control | P-states through the power manager | None | gap |
| CPU usage | Per-processor idle, kernel and user time; `% Processor Utility` | Per-CPU total and idle ticks and busy share, plus per-thread ticks | equal |
| Topology | Processor groups, core and cache sharing | CPUID SMT/core record; feeds the placement tie-break; no cache mask | equal for cores, gap for cache sharing |
| Time source | TSC where trusted; not the scheduler clock | PIT-calibrated LAPIC timer; no TSC use | equal for old hardware |
| More than 4 CPUs | 64 logical processors per group | `O0_MAX_CPUS` = 4; `-smp 4` is tested, CPU 5 and up are not | gap, documented |
| Physical proof | Runs on the target machine | QEMU only; `-smp 4` proves CPU 3 in emulation | gap |

What Ozero does better than the 8.1 reference today: it picks the least busy
eligible CPU for a new ring-3 thread, and it refuses a migration to a CPU that
cannot take a ring-3 thread (`O0_EBUSY`) instead of retrying it silently. Both
are Ozero rules. Neither copies a Windows interface.

## 8. Open questions

- Windows 8.1's exact AP wake sequence is not documented; the sources above describe the
  Windows 10 HAL. Treat the 8.1 detail as inferred.
- No Microsoft document gives client-edition logical-processor limits for 8.1.
- Linux `get_cpu_idle_time_us()` semantics are under active change; the NO_HZ fallback
  described here matches v6.18.
- Ozero has no measurement of idle power or wake latency, so no claim about C-state benefit
  can be made.
- Ozero has no benchmark that compares load-aware placement with the 8.1 round robin on the
  same boot. The new rule is a design choice, not a measured win.
- The `-smp 4` cells prove CPU 2 and CPU 3 only in QEMU. A quad-core Core 2 machine is still
  untested, and `O0_MAX_CPUS` = 4 stays the limit.
- The topology is probed once on the boot processor and applied to every CPU. A machine with
  asymmetric processors would be described wrongly; Ozero does not claim support for one.
- No C-state or P-state control exists, for the reason given in section 6: without an ACPI
  `_CST`/`_PSS` reader, the OS cannot safely choose a state.

## 9. Sources

Windows:

- ACPI system description tables — https://learn.microsoft.com/en-us/windows-hardware/drivers/bringup/acpi-system-description-tables
- Summary of ACPI support in Windows — https://learn.microsoft.com/en-us/windows-hardware/drivers/bringup/summary-of-acpi-support-in-windows
- ACPI 6.5, MADT processor entry order — https://uefi.org/specs/ACPI/6.5/05_ACPI_Software_Programming_Model.html
- Geoff Chappell, HAL versions — https://www.geoffchappell.com/studies/windows/km/hal/history/index.htm
- Satoshi Tanda, initializing application processors on Windows — http://standa-note.blogspot.com/2020/03/initializing-application-processors-on.html
- Windows Internals, 7th ed., part 1 — https://empyreal96.github.io/nt-info-depot/Windows-Internals-PDFs/Windows%20System%20Internals%207e%20Part%201.pdf
- One Windows kernel — https://techcommunity.microsoft.com/blog/windowsosplatform/one-windows-kernel/267142
- Scheduling priorities — https://learn.microsoft.com/en-us/windows/win32/procthread/scheduling-priorities
- Multiple processors — https://learn.microsoft.com/en-us/windows/win32/procthread/multiple-processors
- Processor groups — https://learn.microsoft.com/en-us/windows/win32/procthread/processor-groups
- CPU analysis (WPT) — https://learn.microsoft.com/en-us/windows-hardware/test/wpt/cpu-analysis
- Power and performance tuning — https://learn.microsoft.com/en-us/windows-server/administration/performance-tuning/hardware/power/power-performance-tuning
- Processor power management tuning — https://learn.microsoft.com/en-us/windows-server/administration/performance-tuning/hardware/power/processor-power-management-tuning
- GetSystemTimes — https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-getsystemtimes
- NtQuerySystemInformation — https://learn.microsoft.com/en-us/windows/win32/api/winternl/nf-winternl-ntquerysysteminformation
- Geoff Chappell, SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION — https://www.geoffchappell.com/studies/windows/km/ntoskrnl/api/ex/sysinfo/processor_performance.htm
- CPU usage over 100% with Turbo Boost — https://learn.microsoft.com/en-us/troubleshoot/windows-client/performance/cpu-usage-exceeds-100
- Windows 8.1 system requirements — https://learn.microsoft.com/en-us/archive/blogs/robmar/windows-8-1-system-requirements
- PAE/NX/SSE2 requirement guide — https://learn.microsoft.com/en-us/previous-versions/windows/it-pro/windows-8.1-and-8/dn482072(v=win.10)
- Windows 8.1 hardware certification requirements (PDF) — http://download.microsoft.com/download/7/0/E/70E74967-B0FE-477A-974F-C1ED16EE31DF/windows8-1-hardware-cert-requirements-system.pdf

Linux:

- x86 Kconfig (`X86_MPPARSE`, `X86_X2APIC`, `NR_CPUS`, `HOTPLUG_CPU`) — https://raw.githubusercontent.com/torvalds/linux/master/arch/x86/Kconfig
- x86-64 CPU hotplug spec — https://www.kernel.org/doc/html/latest/arch/x86/x86_64/cpu-hotplug-spec.html
- Generic CPU hotplug — https://www.kernel.org/doc/html/latest/core-api/cpu_hotplug.html
- `smpboot.c` — https://raw.githubusercontent.com/torvalds/linux/master/arch/x86/kernel/smpboot.c
- `head_64.S` — https://github.com/torvalds/linux/blob/master/arch/x86/kernel/head_64.S
- CFS design — https://www.kernel.org/doc/html/latest/scheduler/sched-design-CFS.html
- EEVDF — https://www.kernel.org/doc/html/latest/scheduler/sched-eevdf.html
- Scheduling domains — https://www.kernel.org/doc/html/latest/scheduler/sched-domains.html
- NO_HZ — https://www.kernel.org/doc/html/latest/timers/no_hz.html
- cpuidle — https://www.kernel.org/doc/html/latest/admin-guide/pm/cpuidle.html
- intel_idle — https://www.kernel.org/doc/html/latest/admin-guide/pm/intel_idle.html
- cpufreq — https://www.kernel.org/doc/html/latest/admin-guide/pm/cpufreq.html
- schedutil — https://www.kernel.org/doc/html/latest/scheduler/schedutil.html
- `/proc/stat` fields — https://www.kernel.org/doc/html/latest/filesystems/proc.html
- CPU load sampling caveat — https://www.kernel.org/doc/html/latest/admin-guide/cpu-load.html
- `fs/proc/stat.c` — https://raw.githubusercontent.com/torvalds/linux/v7.0/fs/proc/stat.c
- `kernel/time/tick-sched.c` — https://raw.githubusercontent.com/torvalds/linux/v6.18/kernel/time/tick-sched.c
- `kernel/sched/cputime.c` — https://github.com/torvalds/linux/blob/master/kernel/sched/cputime.c
- cgroup v1 cpuacct — https://www.kernel.org/doc/html/latest/admin-guide/cgroup-v1/cpuacct.html
- cgroup v2 — https://www.kernel.org/doc/html/latest/admin-guide/cgroup-v2.html
- Kernel parameters — https://www.kernel.org/doc/html/latest/admin-guide/kernel-parameters.html
