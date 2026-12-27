# Changelog

All notable changes to `mini-os` are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Added

- **On-Demand Memory Integrity Verification & Allocation Caller Trace (`MINI_OS_MEM_DEBUG`, `MINI_OS_MEM_TRACE`, default `0`, `inc/memory.h`, `src/memory.c`, `arch/arm/cortex-m/port/port.c`, `port.S`, `src/thread.c`)**:
  - **`MINI_OS_MEM_DEBUG` (+ `_TAIL`)**: added `mini_os_memory_check[_ex]()`, `mini_os_slab_check()`, and `mini_os_heap_check()` to physically walk segments, headers, flags, boundary footers, bin lists, `OPEN_SLAB` bitmap pages, and `mini_os_slab_t` slots, plus optional 8-byte tail canary overrun checks returning `MINI_OS_ERR_CORRUPT` (`0 B` overhead when off).
  - **`MINI_OS_MEM_TRACE` (+ `_CAP`, `_DEPTH`, `_FLASH_SIZE`)**: added an open-addressed backward-shift live-allocation table (`mini_os_mem_trace_stats_get()`, `mini_os_mem_trace_find()`, `mini_os_mem_trace_dump()`, `mini_os_mem_trace_reset()`) recording `__builtin_return_address(0)` caller PCs, Cortex-M `mini_os_port_backtrace()` return chains via `mini_os_port_sp_get()`, weak-hooked owner thread & tick, and pool-deinit cleanup (`0 B` `.bss` and zero scheduler coupling when off).

- **Single-Core Tickless Idle Sleep (`MINI_OS_TICKLESS_IDLE`, `inc/schedule.h`, `src/schedule.c`, `src/thread.c`, `arch/arm/cortex-m/port/port.S`)**:
  - Added single-core low-power SysTick tickless sleep (`WFI`, `PENDSTSET` genuine ISR tick stepping, `MINI_OS_TICKLESS_MIN_TICKS` / `_MAX_TICKS` / `_STOP_COMP_CYCLES`), wake-lock reference counting (`mini_os_lp_lock()` / `mini_os_lp_unlock()`), and deep-sleep enter/exit board hooks (`mini_os_lp_set_hooks()`); increased default `MINI_OS_DEFAULT_IDLE_STACK_SIZE` to `512` B when enabled.

- **High-End Aligned Splitting, Dynamic 16 B-Quantum Dual-Bitmap Pages (`CONFIG_OPEN_SLAB`), and Standalone `mini_os_slab_t` (`inc/memory.h`, `inc/mem_heap.h`, `src/memory.c`, `docs/memory_benchmark.md`)**:
  - **#2 High-end aligned allocation**: `mini_os_memory_freelist_alloc_aligned()` splits aligned blocks downward from block tops (`ALIGN_DOWN`) with enforced 8-byte size/align alignment so DMA and page allocations stay clear of the lower contiguous heap.
  - **#3 Dual-bitmap dynamic 1 KiB pages (`CONFIG_OPEN_SLAB`)**: replaced fixed size-class dynamic slabs with `16 B`-quantum (`64`-slot) `1 KiB` pages (`busy_bm` + `end_bm`, SWAR O(log k) bit-run finding, 4 availability buckets, bloom-filtered O(1) non-bitmap `free()`, interior/header/double-free rejection, and empty-page coalescing back to freelist); supports coexistence with `CONFIG_MINI_OS_SLAB_STATIC`.
  - **Compiler-trimmed `.bss` static slab & caller-owned `mini_os_slab_t`**: kept `CONFIG_MINI_OS_SLAB_STATIC` at `0 B` `.bss` when disabled, defaulted `MINI_OS_SLAB_STATIC_SIZE` to `MINI_OS_SLAB_CLASS_COUNT * 1024 B`, and added `mini_os_slab_init()` / `deinit()` / `alloc[_isr]()` / `free[_isr]()` / `used()` / `peak()` / `reset_peak()` supporting both multi-class paged (`slot_size == 0`) and uniform fixed-slot (`slot_size > 0`) caller-supplied buffers.
  - Added pure-English benchmark report [`docs/memory_benchmark.md`](docs/memory_benchmark.md) and expanded verification across `-m64` ASan+UBSan, `-m32`, 4-thread SMP ASan, bare-metal Cortex-M7 QEMU, QEMU kernel suite (`236 pass, 0 fail`), Renode SMP suite (`45 pass, 0 fail`), and 6-target `-Werror` matrix.

- **Immediate Cross-Core PI Preemption & SMP Concurrency Documentation (`src/thread.c`, `test/smp/`, `docs/mini-os.md`, `README.md`)**:
  - Updated `mini_os_thread_sched_attrs_apply()` and `mini_os_thread_set_deadline()` to capture relinked runnable remote threads under the scheduler lock and invoke `mini_os_schedule_preempt_core(target_core)` after lock release, eliminating the up-to-1-tick priority-inversion delay when a remote mutex holder is `READY` behind an intermediate-priority thread while keeping local-core `mutex_unlock()` handoffs unpreempted.
  - Added sub-tick remote IPI preemption regression check inside `case_mutex_pi_chain_smp` (`test/smp/cases/src/case-heavy-lock-storm.cc`, Renode SMP `45 pass, 0 fail`).
  - Added explicit documentation explaining why priority-based mutual exclusion fails under `MINI_OS_SMP = 1` and detailing explicit sync APIs vs. single-core affinity pinning (`mini_os_thread_create_affinity[_static]()`, `mini_os_thread_set_affinity()`, `mini_os_thread_set_timeslice(t, 0)`).

- **Symmetric Multi-Core (SMP) Scheduler, IPI Mailbox & Per-Core Workqueue (`MINI_OS_SMP`, `MINI_OS_WORKQUEUE`, `inc/ipi.h`, `inc/workqueue.h`, `inc/critical.h`, `inc/spinlock.h`)**:
  - Added per-core private scheduler runqueues (`g_cpu_sched[MINI_OS_CPU_NUM]`), time wheels, and `SCHED_DEADLINE` admission, with CPU affinity masks, load-balanced `mini_os_schedule_pick_core()`, idle-core work stealing (`mini_os_schedule_idle_pull()`), migration cooldown (`MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS`), DL bandwidth threshold (`MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT`), optional per-core vs. primary-tick IPIs (`MINI_OS_SMP_PER_CORE_SYSTICK`), and non-coherent M7 D-cache handoff sync (`MINI_OS_SMP_CACHE_COHERENT`).
  - Added per-core coalesced atomic-bitmap + lock-free MPSC payload IPI mailboxes (`mini_os_ipi_send()`, `mini_os_ipi_send_msg()`, `mini_os_ipi_handler()`) and lock-free per-core MPSC interrupt bottom-half workqueue (`mini_os_workqueue.c`, auto-bridged by `mini-tree`'s `bh/work_queue.h` when `CONFIG_OS_MINI_OS` is enabled).
  - Unified spinlocks and critical sections under `inc/critical.h` / `inc/spinlock.h` (reentrant IRQ masking when `MINI_OS_SMP = 0`; local IRQ mask + same-core recursive CAS lock when `MINI_OS_SMP = 1`) with Level 1–5 hierarchical domain locks and striped `MINI_OS_WAIT_LOCK_BUCKETS` (`src/critical_internal.h`).
  - Added 4-core Cortex-M7 (`nxp-s32k388`) Renode SMP test suite (`test/smp/`, 12 cases, 45 checks) and QEMU Phase 10 (`test/qemu/t10_ipi_and_workqueue.c`, 19 checks; `221 pass, 0 fail`).

- **ARMv7-M Hardware MPU Sandbox, Controlled `SVC` Gate & `MemManage` Isolation (`MINI_OS_MPU`, default `0`, Cortex-M3/M4/M7)**:
  - **Power-of-2 aligned allocator (`inc/memory.h`, `src/memory.c`)**: added `mini_os_memory_alloc_aligned()` and `mini_os_malloc_aligned()` returning blocks aligned to any power-of-2 boundary (freed cleanly with standard `mini_os_free()`).
  - **Mixed-privilege hardware sandbox (`inc/mpu.h`, `src/mpu.c`, `inc/thread.h`, `src/thread.c`, `src/schedule.c`)**: enables `MPU_CTRL = ENABLE | PRIVDEFENA` so privileged drivers keep background access while `mini_os_thread_create_unprivileged[_static]()` confines sandboxed threads (`CONTROL.nPRIV = 1`) to Region 0 (Flash RX, configurable via `MINI_OS_MPU_FLASH_BASE`/`SIZE`), Region 1 (optional `mini_os_mpu_set_shared_region()`), Region 2 (power-of-2 aligned PSP stack, `RW+XN`), and Regions 3..7 (`MINI_OS_MPU_REGION_SLOTS = 5` dynamic per-thread slots reloaded on context switch). `mbox` opens `RW` on `acquire_send` / `RO` on `claim`, revokes hardware slots on `post` / `release`, and auto-recovers dead holders if a faulted/exited thread left a parcel in `FILLING`/`CLAIMED`.
  - **Transparent `.mini_os_syscalls` `SVC` gate & `MemManage` single-thread fault isolation (`arch/arm/cortex-m/port/port.S`, `port.c`)**: standard public thread, sync, `topic`, and `mbox` APIs dispatch transparently through `mini_os_syscall()` for `nPRIV = 1` callers. `svc_handler` verifies stacked `PC` lies inside `[__mini_os_syscalls_start, __mini_os_syscalls_end)` before elevating privilege (`SVC #0xFE`), `mini_os_syscall()` validates object handles & user pointers (`mini_os_mpu_ptr_accessible()`) and restores `nPRIV = 1` on exit, and `memmanage_handler` invokes `mini_os_mpu_set_fault_hook()` before terminating only the offending unprivileged thread (`mini_os_thread_fault_terminate()`).
  - **QEMU Cortex-M7 test coverage (`test/qemu/t09_mpu_isolation.c`)**: added Phase 09.

### Changed

- **`port.S` & Kernel Consolidation (`arch/arm/cortex-m/port/port.S`, `src/*.c`)**:
  - Fixed FPU `pendsv_handler` 8-byte stack alignment (`push {r2, lr}`), removed redundant FP-frame check (`tst lr, #0x10`), reused `core_id` across `mini_os_schedule_switch_core()`, added `.mini_os_syscalls` `SVC #0xFE` assembly fast path, extracted shared IRQ/context-restore/cache-loop macros, tightened M3/M4/M7 `mini_os_port_in_isr()`, and consolidated shared sync/scheduler/memory helpers across `src/*.c` (`-416` net lines).
- **Scheduler & Allocator Performance (`src/schedule.c`, `src/mutex.c`, `src/memory.c`, `src/permission.c`)**:
  - Forced `MINI_OS_TIME_SLICE = 1` with uniform `MINI_OS_DEFAULT_TIME_SLICE = 5` under SMP while skipping time-slice PendSV yields when no same-priority peer is ready; added O(1) EDF/DL head/tail insertion fast paths; merged mutex PI/DI propagation into a single sorted relink pass; switched `memory.c` freelist to address-sorted O(1) neighbor coalescing; and compacted active entries in `permission.c`.

- **Object Whitelist Permission Layer, Global Integrity Hook & Guarded IPC (`MINI_OS_PERMISSION`, default `0`)**:
  - **Orthogonal object whitelist (`inc/permission.h`, `src/permission.c`, `inc/obj.h`)**: attaches an optional `mini_os_permission_t` descriptor (dynamic `mini_os_permission_enable()` or zero-heap `mini_os_permission_enable_static()`) to `mini_os_obj_t`. Existing `semaphore`, `mutex`, `queue`, and `event` APIs remain unchanged and enforce `READ` / `WRITE` / `RW` / `ISR` permissions automatically once enabled (rejecting unauthorized `mutex_lock` upfront before priority/deadline inheritance can run). Supports runtime `add`, `remove` (immediately evicting blocked waiters with `MINI_OS_ERR_PERM`), `clear`, `set_isr_allowed`, `seal` (permanent freeze), monotonic TCB `thread_uid` anti-spoofing across TCB reuse, and `mini_os_port_in_isr()` ISR context isolation.
  - **Single global payload verification hook (`mini_os_permission_set_verify_hook()`)**: executes user-supplied integrity algorithms (e.g. hardware CRC32, FNV-1a, or full 256-bit SHA-256 via `MINI_OS_PERMISSION_DIGEST_SIZE`, default `32`) in thread context with interrupts unmasked; latches `MINI_OS_ERR_CORRUPT` on raw-pointer tampering until admin `recover()`.
  - **One-to-many publish-subscribe state mailbox (`inc/topic.h`, `src/topic.c`)**: `mini_os_topic_create[_static]()`, `publish[_isr]()`, `read[_cursor]()`, `peek()`, and `recover()` with independent per-subscriber unread sequence cursors stored in each whitelisted thread's permission slot.
  - **Zero-copy ownership-transfer mailbox (`inc/mbox.h`, `src/mbox.c`)**: `mini_os_mbox_create[_static]()`, `acquire_send()`, `post()` (optional directed target thread; immediately revokes sender ownership), `claim()`, `release()` (detecting read-only `const`-cast mutations), and `recover()` with zero `memcpy` on the data path, plus reserved `mini_os_port_mpu_*` inline port hooks (`inc/port.h`) for future hardware MPU/PMP enforcement.
  - **QEMU Cortex-M7 test coverage (`test/qemu/t08_permission_and_ipc.c`)**: added Phase 08 (28 assertions; full suite `194 pass, 0 fail`).

- **Prime-Slot Sorted Time Wheel (`MINI_OS_TICK_WHEEL_OPT`, enabled by default)** (`inc/mini_config.h`, `src/schedule.c`, `src/timer.c`):
  - **31-slot Mersenne prime wheel (`2^5 - 1 = 31`)**: eliminates power-of-two (`32`-slot) harmonic slot collisions across common periodic intervals (`4, 8, 10, 16, 20, 32, 50, 64, 100, 200, 500, 1000` ticks) while fitting the entire wheel occupancy bitmap inside a single 32-bit word (`bits 0..30`).
  - **Division-free `mini_os_wheel_mod31()` (`inc/schedule.h`)**: single-comparison fast path for `x < 62`, reciprocal `UMULL` on Cortex-M3/M4/M7, and 4-step Mersenne shift-and-add bit-folding on Cortex-M0/M0+ (exhaustively verified across all `2^32` unsigned values, emitting zero `__aeabi_uidivmod` calls). Relative slot indexing (`(slot + ticks) % 31`) avoids the 4-slot discontinuity across 32-bit `g_global_tick` wrap-around (`2^32 mod 31 = 4`).
  - **31-bit occupancy bitmap + contiguous `slot_min_expire[31]` array**: empty slots and non-due multi-revolution buckets exit `mini_os_systick_handler()` in O(1) without dereferencing any linked-list node pointers.
  - **Phase-separated & scattered timer creation (`inc/timer.h`, `src/timer.c`)**: `mini_os_timer_create_phased[_static]()` separates initial delay (`init_tick`) from reload period (`trigger_tick`) and optionally scatters boot-time periodic timers across `[1 .. scatter_max]` ticks via a division-free Weyl/Lemire sequence (`MINI_OS_TIMER_SCATTER_MAX`, default `31`).
  - **Policy-branched timer APIs (`inc/timer.h`, `src/timer.c`)**:
    - *Deterministic ISR latency (`DEFER`)*: `mini_os_timer_create_defer[_static]()` probes `+1 .. max_defer_slots` forward when the target bucket load reaches `MINI_OS_TIMER_DEFER_THRESHOLD` (default `4`), capping worst-case single-tick callback bursts.
    - *Tickless power saving (`COALESCE`)*: `mini_os_timer_create_coalesce[_static]()` scans occupied slots in `[expire, expire + coalesce_window]` via rotated 31-bit bitmap + `MINI_OS_CTZ` and snaps `SOFT` timers to the earliest existing wakeup tick.
  - **Tickless idle sleep support (`inc/schedule.h`, `inc/timer.h`)**: `mini_os_tickless_next_delta()` and `mini_os_timer_next_expire_delta()` maintain an O(1) `nearest_expire` cache with `O(popcount(bitmap)) <= 31` lazy rebuild on earliest-node expiry/removal; `mini_os_tickless_step()` and `mini_os_timer_tick_advance()` jump arbitrary multi-revolution tick deltas in O(1) while handling early wakeups and hardware oversleep.
- **QEMU Cortex-M7 test coverage (`test/qemu/t07_timer_and_stress.c`)**: added 11 assertions covering multi-revolution sorted early-exit, `init_delay != period`, startup phase scattering, `DEFER` congestion shifting, `COALESCE` wakeup snapping, `nearest_expire` lazy bitmap rebuild, and multi-revolution `mini_os_tickless_step()` (`166 pass, 0 fail`).

### Changed

- **Absolute `expire_tick` & ascending bucket ordering (`MINI_OS_TICK_WHEEL_OPT = 1`)**:
  - Replaced per-revolution `round` countdown (`round--` SRAM writes on every non-expiring pass) with unsigned 32-bit `expire_tick` evaluated via wrap-safe two's-complement difference `(int32_t)(expire_tick - now) <= 0` (`sizeof(mini_os_thread_t)` unchanged).
  - Ordered each bucket by ascending `expire_tick` (with O(1) empty, `< slot_min_expire` head-prepend, and `>= tail->expire_tick` tail-append fast paths), allowing ISR traversal to stop (`break`) on the first future node.
  - Advanced `g_global_tick` at the start of `mini_os_systick_handler()` under `MINI_OS_TICK_WHEEL_OPT = 1` so thread wheel, `SCHED_DEADLINE` replenishment, and timer wheel share one consistent `now` timestamp.
- **Thread suspend unlink path (`src/thread.c`)**: routed `BLOCKED` wheel detachment in `mini_os_thread_suspend()` through `mini_os_wheel_remove()` so occupancy bitmaps and `slot_min_expire` caches remain synchronized.

### Architecture Comparison & Trade-Offs (`MINI_OS_TICK_WHEEL_OPT = 1` vs `0`)

| Metric / Workload (Host & ARM Codegen Benchmark) | Classic 32-Slot Wheel (`OPT = 0`) | 31-Prime Sorted Wheel (`OPT = 1`) |
| :--- | :--- | :--- |
| **128 harmonic periodic timers (`4..2000 ms`, 200k ticks)** | `8 / 32` slots used; **128 callbacks/tick peak**; `422.5k` `round--` writes (`19.2 ms`) | **`31 / 31` slots used**; **`10` callbacks/tick peak (`-92.2%`)** with Scatter+Defer; **`0` `round--` writes** (`31.2–56.8 ms`) |
| **64 long-period timers (`0.5..28.8 s`, 500k ticks)** | `1,002,007` ISR node reads; `996,954` `round--` dirty writes (`6.97 ms`) | **`9,487` ISR node reads (`105.6x` fewer)**; **`0` dirty writes** (`6.54 ms`) |
| **High-churn sync timeouts (256 waiters, 1.6M insert+cancel)** | `0` insert comparisons; `0.80M–1.49M` ISR reads (**`11.7–16.9 ms` thread+ISR total**) | **`6.0k–14.6k` ISR reads (`55x–247x` fewer)**, `0` dirty writes; `1.0–4.2` cmps/insert (`25.2–72.3 ms` thread+ISR total) |
| **Tickless idle sleep (64 IoT soft timers, 600k ticks)** | `O(W + N)` scan/jump: `11.69M` reads, `1.12M` writes (`64.9 ms`, `121.8k` wakeups) | **`3.68x` faster (`17.6 ms`)**; `COALESCE` (`5 / 15 ms` slack) cuts wakeups to **`87.9k (-27.8%)` / `52.1k (-57.2%)`** |
| **Memory delta** | Baseline | `TCB`: `+0 B`; `mini_os_timer_t`: `+8 B`; static `.bss`: `~+136 B` (thread wheel) / `~+168 B` (timer wheel) |

- **When to keep `MINI_OS_TICK_WHEEL_OPT = 1` (default)**: hard real-time systems requiring bounded SysTick ISR latency, applications with multi-second timers/watchdogs, Cortex-M7 D-cache / low-power SRAM targets avoiding `round--` write traffic, and all Tickless idle firmware.
- **When to select `MINI_OS_TICK_WHEEL_OPT = 0`**: always-awake firmware with extreme thread-side IPC timeout churn (where >95% of random-duration sync waits cancel within 1–2 ticks) or ultra-constrained (< 4 KB SRAM) targets trimming every ~300 B of `.bss`.
