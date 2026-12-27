# mini-os

A freestanding, architecture-independent real-time operating system (RTOS) kernel with zero `libc` dependency, designed both as a standalone static library (`libmini-os.a`) and as the native in-tree kernel backend of **`mini-tree`**. Its kernel core runs on any architecture once an `arch/` port is supplied (**ARM Cortex-M M0/M0+/M3/M4/M7** is currently implemented; `arch/risc-v/` is reserved for a RISC-V port).

> Full kernel architecture, API semantics, Kconfig reference, porting notes, and detailed UP/SMP footprint benchmarks: [`docs/mini-os.md`](docs/mini-os.md)

---

## Core Architecture

The kernel separates its portable scheduler, synchronization, IPC, and memory core (`src/`, `inc/`) from clean target port layers (`arch/arm/cortex-m/port/port.S` + `port.c` currently implemented; `arch/risc-v/` reserved for RISC-V; adding a new architecture requires zero changes to `src/` or `inc/`, and core C uses zero inline assembly).

| Subsystem | Capabilities |
| :--- | :--- |
| **Scheduler (`UP` & `SMP`)** | 32 priority levels (`0` = highest, `MINI_OS_PRIORITY - 1` = idle) via O(1) `CTZ` ready bitmap; switchable single-core (`MINI_OS_SMP = 0`) or private per-core runqueues (`MINI_OS_SMP = 1`, `MINI_OS_CPU_NUM`) with CPU affinity bitmasks, load-aware core selection (`pick_core`), cooldown-guarded idle pulling, single-core wakeup fast paths, non-coherent M7 D-Cache skipping via `last_core`, uniform SMP round-robin time slicing (skipping rotation with no peer), 31-slot Mersenne prime sorted time wheel (`MINI_OS_TICK_WHEEL_OPT`), single-core automatic Tickless low-power sleep (`MINI_OS_TICKLESS_IDLE` + `mini_os_lp_*` wake locks / deep-sleep hooks), same-priority `SCHED_EDF`, and per-core admitted `SCHED_DEADLINE` (CBS + GRUB reclaiming) |
| **Threads** | Dynamic and static creation (including affinity-pinned and MPU-sandboxed unprivileged threads), suspend / resume, runtime priority and timeslice updates (with PI rollback), explicit `yield`, tick / millisecond / deadline delays, exit cleanup hooks, per-core idle hook, and optional join / detach |
| **Mutex & PI** | Optional recursive locking; priority- and deadline-ordered waitlists (`DL` -> priority -> `EDF` -> FIFO); transitive priority and deadline inheritance with early-exit propagation, immediate remote-core PI preemption via IPI under SMP, and `kill_held` force-release on owner deletion |
| **Sync & Queues** | Counting / binary semaphores (`to_binary` / `to_counting`, `*_isr`, `kill`); optional 32-bit `event` objects (`OR` / `WHOLE`, snapshot consumption, `bit_refs[32]` O(popcount) tracking, `AUTO_CLEAR` thundering-herd suppression); fixed-size FIFO message queues; unified SMP-aware critical sections & reentrant spinlocks (`inc/critical.h`, `inc/spinlock.h`) |
| **Guarded IPC & MPU Sandbox** | Optional per-object thread ACL whitelist (`MINI_OS_PERMISSION`, `READ`/`WRITE`/`RW`/`ISR` grants, runtime evict, `seal`, monotonic `thread_uid` anti-spoofing), single global verify hook (`CRC` / `FNV-1a` / `SHA-256`), one-to-many `topic` state pub-sub, zero-copy `mbox` ownership-transfer (with dead-holder auto-recovery), and ARMv7-M hardware `MPU` sandbox (`MINI_OS_MPU`: `.mini_os_syscalls` `SVC` gate, `nPRIV = 1` isolated PSP stack + 5 dynamic slots, `MemManage` single-thread kill) |
| **IPI & Workqueue** | Per-core coalesced atomic bitmap + lock-free MPSC payload IPI mailboxes (`inc/ipi.h`), plus optional lock-free per-core MPSC bottom-half workqueue (`MINI_OS_WORKQUEUE`, `CLZ` priority levels, `RERUN` coalescing, `SEQ_CST` wakeup skip when actively draining) |
| **Timers** | Optional `HARD` (ISR context) and `SOFT` (service thread) timers on a 31-slot prime wheel with phase scattering, `DEFER` congestion bound, and Tickless `COALESCE` wakeup snapping |
| **Memory Manager** | O(1) 23-bin segregated free lists (`bin_bitmap` + `free_bins[23]`) with compact 8-byte allocated headers (reusing free payload for links + 4-byte boundary tags for O(1) coalescing), high-end power-of-2 aligned allocation (`mini_os_malloc_aligned()`), dual-magic double-free protection, linker-defined heap (`0 B` in `.bss`), optional `CONFIG_OPEN_SLAB` dynamic 16 B-quantum dual-bitmap 1 KiB page allocator (16..128 B default with SWAR O(log k) run finding, 4 tightest-fit buckets, bloom-filtered O(1) `free()`, interior-pointer rejection, and empty-page coalescing), optional config-sized `.bss` `CONFIG_MINI_OS_SLAB_STATIC` (`0 B` `.bss` when off), standalone caller-owned `mini_os_slab_t` API (multi-class or uniform fixed-slot), standalone bare-metal reuse (`memory.c` has no scheduler dependency), and per-pool SMP spinlocks |
| **Port & Safety** | Pure `.S` context switching and IRQ masking (`PRIMASK` or `BASEPRI` zero-latency threshold on M3/M4/M7), fail-fast `CPUID` mismatch probe, lazy / SMP FPU stacking, M7 L1 I/D-Cache maintenance, SMP secondary core bringup, and per-core MSP overflow sentinels |

> **SMP Synchronization Rule (`MINI_OS_SMP = 1`)**: Relying on thread priority differences or equal-priority non-preemption ("priority mutual exclusion") is invalid under SMP because cores execute concurrently and time slicing defaults on. Always synchronize shared state with `mini_os_mutex_*`, `mini_os_spinlock_*`, `MINI_OS_ENTER_CRITICAL[_STRICT]()`, or `MINI_OS_ATOMIC_*`. Legacy single-core UP task groups that rely on single-core serialization must pin all cooperating threads to the same core (`mini_os_thread_create_affinity` / `mini_os_thread_set_affinity`) and call `mini_os_thread_set_timeslice(thread, 0)`.

---

## Measured Memory Footprint

Measured with `arm-none-eabi-gcc 16.2.0` (`-std=c11 -Os -ffunction-sections -fdata-sections -fno-common`, `-Wl,--gc-sections --specs=nano.specs --specs=nosys.specs -nostartfiles`, `text / data / bss` in bytes). Because the heap is placed between `.bss` and the main stack via the linker script, **heap capacity adds `0 B` to `.bss`**.

| Build Profile | `libmini-os.a` Archive (`text / data / bss`) | Minimal FW (`text / data / bss`) | Full Active FW (`Flash / Static RAM`) |
| :--- | :--- | :--- | :--- |
| `M0 UP` Minimal (`TICK_WHEEL_OPT=0`, core only) | `12199 / 8 / 958` | `6004 / 8 / 960` | `6,972 B / 968 B` |
| `M0 UP` Default Core (`TICK_WHEEL_OPT=1`, core only) | `12987 / 8 / 1086` | `6716 / 8 / 1088` | `7,684 B / 1,096 B` |
| `M7 UP` Minimal Core (optional features `0`) | `12681 / 12 / 1086` | `6620 / 12 / 1088` | `7,556 B / 1,100 B` |
| `M7 UP` Full + MPU (all features; QEMU config) | `37011 / 40 / 2794` | `21352 / 40 / 1736` | `26,120 B / 2,864 B` |
| `M7 SMP` 2-Core Minimal (optional features `0`) | `16747 / 12 / 2186` | `9728 / 12 / 2104` | `10,688 B / 2,116 B` |
| `M7 SMP` 2-Core Full + MPU (coherent) | `42799 / 40 / 4119` | `25568 / 40 / 3204` | `30,616 B / 4,168 B` |
| `M7 SMP` 4-Core Full + MPU (coherent; Renode config) | `42759 / 40 / 5913` | `25500 / 40 / 4988` | `30,548 B / 5,952 B` |
| `M7 SMP` 4-Core Full + MPU (`SMP_CACHE_COHERENT=0`) | `43047 / 40 / 5913` | `25720 / 40 / 4988` | `30,768 B / 5,952 B` |

Per-module breakdowns and `sizeof(...)` object tables are documented in [`docs/mini-os.md` §9](docs/mini-os.md#9-measured-memory-footprint). Heap fragmentation, throughput, and allocator `.bss` benchmarks are in [`docs/memory_benchmark.md`](docs/memory_benchmark.md).

---

## Configuration (`inc/mini_config.h`)

Configuration switches resolve in three tiers: `CONFIG_<NAME>` (`mini-tree` Kconfig `<config.h>`) -> external `-D MINI_OS_<NAME>` -> built-in default in `inc/mini_config.h`. Always test switches with `#if`, never `#ifdef`.

| Feature | Switch | Default |
| :--- | :--- | :--- |
| Architecture (`0`=M0/M0+, `1`=M3, `2`=M4, `3`=M7) | `MINI_OS_ARCH` (`CONFIG_ARCH`) | `MINI_OS_ARCH_M4` |
| SMP scheduler & core count (`MINI_OS_CPU_NUM`) | `MINI_OS_SMP` | `0` |
| Hardware D-Cache coherency (`0` = M7 non-coherent flush/inv) | `MINI_OS_SMP_CACHE_COHERENT` | `1` |
| Prime sorted wheel + Tickless hooks | `MINI_OS_TICK_WHEEL_OPT` | `1` |
| Single-core Tickless idle low-power sleep & `mini_os_lp_*` APIs (`MINI_OS_TICKLESS_MIN_TICKS` / `_MAX_TICKS` / `_STOP_COMP_CYCLES`) | `MINI_OS_TICKLESS_IDLE` | `0` |
| Same-priority time slicing (`MINI_OS_DEFAULT_TIME_SLICE`) | `MINI_OS_TIME_SLICE` | `1` if SMP, else `0` |
| FPU s16–s31 save on M4F/M7 | `MINI_OS_USE_FPU` | `1` (if FPU) |
| BASEPRI masking (`MINI_OS_IRQ_MAX_SYSCALL_PRIORITY`) | `MINI_OS_IRQ_USE_BASEPRI` | `0` |
| `HARD`/`SOFT` software timers | `MINI_OS_TIMER` | `0` |
| 32-bit event groups | `MINI_OS_EVENT` | `0` |
| Thread detach / join | `MINI_OS_THREAD_DETACH` | `0` |
| Name registry lookup | `MINI_OS_FIND_BY_NAME` | `0` |
| 64-bit tick counter | `MINI_OS_LONG_TIME` | `0` |
| Stack overflow sentinel check | `MINI_OS_STACK_OVERFLOW_CHECK` | `0` |
| Same-priority EDF / CBS `SCHED_DEADLINE` | `MINI_OS_THREAD_EDF` / `MINI_OS_THREAD_DEADLINE` | `0` / `0` |
| ACL whitelist, global verify hook, `topic` & zero-copy `mbox` | `MINI_OS_PERMISSION` | `0` |
| Hardware MPU sandbox, `SVC` gate & `MemManage` kill (M3/M4/M7) | `MINI_OS_MPU` | `0` |
| Per-core lock-free MPSC bottom-half workqueue | `MINI_OS_WORKQUEUE` | `0` |
| Dynamic 16 B-quantum bitmap pages / built-in static `.bss` slab | `CONFIG_OPEN_SLAB` / `CONFIG_MINI_OS_SLAB_STATIC` (+ `_SIZE`) | `off` |
| Heap integrity walk & tail canary (`mini_os_memory_check` / `mini_os_heap_check`) | `MINI_OS_MEM_DEBUG` (+ `_TAIL`) | `0` |
| Allocation caller trace & leak tracking (`mini_os_mem_trace_*`) | `MINI_OS_MEM_TRACE` (+ `_CAP` / `_DEPTH`) | `0` |

> **CMake & `.config` Note**: `CMakeLists.txt` conditionally adds optional source files (`timer.c`, `event.c`, `permission.c`, `topic.c`, `mbox.c`, `mpu.c`, `workqueue.c`) from `.config` (`=y`). If `.config` exists and you toggle features solely via `-D`, include the matching `.c` files in your target.

---

## Linker Heap Region

Define `__mini_os_heap_start` and `__mini_os_heap_end` in your board linker script (or `INCLUDE` [`mini-os-heap.ld`](mini-os-heap.ld)):

```ld
__mini_os_heap_start = ALIGN(8);
__mini_os_heap_end   = _estack - 0x800;   /* reserve MSP stack */
```

---

## Build & Verification

Requires `arm-none-eabi-gcc` (or Clang) and `ninja` (GNU extensions such as `__attribute__((constructor))` are required; **Keil ARMCC is not supported**). See [`test/README.md`](test/README.md) for test architecture details.

```sh
# Build standalone library libmini-os.a
cmake --preset Debug          # or Release
cmake --build --preset Debug

# Run QEMU Cortex-M7 kernel suite (11 phases, 236 checks -> 0 fail)
./test/qemu/run.sh

# Run Renode 4-core Cortex-M7 nxp-s32k388 SMP suite (12 cases, 45 checks -> 0 fail)
./test/smp/run.sh
```

---

## Repository Layout

- `inc/` — Public kernel headers and internal configuration resolution (`mini_config.h`, `schedule.h`, `thread.h`, `memory.h`, `critical.h`, `spinlock.h`, `ipi.h`, `workqueue.h`, `mpu.h`, `permission.h`, `topic.h`, `mbox.h`, `event.h`, `timer.h`, `mutex.h`, `semaphore.h`, `queue.h`, `obj.h`, `list.h`, `redef.h`)
- `src/` — Architecture-independent kernel implementation (`schedule.c`, `thread.c`, `memory.c`, `mutex.c`, `semaphore.c`, `queue.c`, `event.c`, `timer.c`, `permission.c`, `topic.c`, `mbox.c`, `mpu.c`, `workqueue.c`, `critical_internal.h`)
- `arch/` — Architecture port layer (`arm/cortex-m/port/` implemented; `risc-v/` reserved for future RISC-V port)
- `test/` — Standalone QEMU Cortex-M7 (`test/qemu/`) and 4-core Renode SMP (`test/smp/`) verification suites
- `docs/` — Detailed kernel architecture & footprint documentation ([`docs/mini-os.md`](docs/mini-os.md), [`docs/memory_benchmark.md`](docs/memory_benchmark.md))

---

## Acknowledgments & License

Design and implementation draw inspiration from FreeRTOS, RT-Thread, Zephyr, and Linux.
Licensed under **Apache-2.0** — see [`LICENSE`](LICENSE).
