# mini-os Kernel (lib/mini-os)

> Minimal, freestanding, architecture-independent RTOS kernel for `mini_tree` with no `libc` dependency and the smallest footprint among the four OS backends. Currently ships the ARM Cortex-M port (`M0/M0+/M3/M4/M7`), with `arch/risc-v/` and additional architectures pluggable via `arch/` without changing the kernel core. This document covers its scheduler, time wheels, threads and synchronization primitives, memory allocator, port layer, Kconfig options, and `mini_tree` integration.

| Item | Details |
| :--- | :--- |
| **Audience** | Developers debugging kernel behavior, wiring boards, or trimming footprint |
| **Prerequisites** | [architecture.md](../../../docs/en/architecture.md) (layering), [backend_switching.md](../../../docs/en/backend_switching.md) (OS backends), [getting_started.md](../../../docs/en/getting_started.md) (dual-track Kconfig) |
| **Source** | `lib/mini-os/` (`src/` kernel · `inc/` headers · `arch/arm/cortex-m/port/` port layer) |
| **License** | Apache-2.0 (inspired by FreeRTOS, RT-Thread, Zephyr, and Linux) |

---

## Table of Contents

1. [Positioning and Feature Overview](#1-positioning-and-feature-overview)
2. [Scheduler](#2-scheduler)
3. [Threads and Synchronization Primitives](#3-threads-and-synchronization-primitives)
4. [Timers](#4-timers)
5. [Memory Management](#5-memory-management)
6. [Port Layer](#6-port-layer)
7. [Configuration System](#7-configuration-system)
8. [Integration with mini_tree](#8-integration-with-mini_tree)
9. [Measured Memory Footprint](#9-measured-memory-footprint)
10. [Standalone Build](#10-standalone-build)

---

## 1. Positioning and Feature Overview

`mini-os` is the in-tree minimal RTOS kernel, built around four design goals:

- **Minimal footprint**: lowest `text` and `bss` among all four OS backends (see [memory_footprint.md](../../../docs/en/memory_footprint.md) §4).
- **Freestanding**: zero `libc` dependency (uses only compiler-provided `<stddef.h>`), with an in-tree heap and slab allocator.
- **Portable architecture layer**: kernel core (`src/`, `inc/`) is architecture-independent; currently includes the **ARM Cortex-M (`M0/M0+/M3/M4/M7`)** port under `arch/arm/cortex-m/`, with `arch/risc-v/` reserved for RISC-V and any additional target wired purely via `arch/`.
- **GCC / Clang toolchains**: relies on GNU extensions such as `__attribute__((constructor))`; Keil ARMCC is not supported.

| Subsystem | Capabilities |
| :--- | :--- |
| Scheduling | 32-level priority preemption, O(1) CTZ ready bitmap, single-core or SMP per-core runqueues (`MINI_OS_SMP`) with affinity/load-pick/idle-pull migration, uniform SMP time slicing with no-peer skip, 31-slot prime sorted time wheel (`MINI_OS_TICK_WHEEL_OPT`), single-core automatic Tickless low-power idle (`MINI_OS_TICKLESS_IDLE` + `mini_os_lp_*`), and optional EDF / `SCHED_DEADLINE` (CBS + GRUB reclaiming + O(1) head/tail fast paths) |
| Thread | Dynamic and static creation (including affinity-bound and MPU-sandboxed unprivileged threads), suspend/resume, dynamic priority & timeslice changes (with PI rollback), cleanup callback, idle hook, and optional detach/join |
| Sync | Counting/binary semaphores, optional recursive mutexes with chained PI/DI and remote-core IPI preemption, optional 32-bit bitmap event objects, and unified SMP-aware `critical.h`/`spinlock.h` locks |
| Communication | Fixed-size message queues (`queue`), one-to-many pub-sub state topics (`topic`), zero-copy ownership-transfer mailboxes (`mbox`), coalesced bitmap + MPSC payload IPI mailboxes (`ipi`), and lock-free per-core bottom-half workqueues (`workqueue`) |
| Protection | Optional per-object whitelist (`MINI_OS_PERMISSION`) with `thread_uid` anti-spoofing and global payload verify hook, plus ARMv7-M hardware MPU sandbox (`MINI_OS_MPU`) with `.mini_os_syscalls` `SVC` gate and `MemManage` single-thread fault isolation |
| Timer | Optional `HARD` (tick/ISR context) and `SOFT` (dedicated service thread) timers on a separate timer wheel (`phased`/`defer`/`coalesce`) |
| Memory | O(1) 23-bin segregated free lists (`bin_bitmap` + compact 8-byte allocated headers + boundary-tag adjacent coalescing, high-end `mini_os_malloc_aligned` splitting, dual-magic double-free detection), optional `CONFIG_OPEN_SLAB` dynamic 16 B-quantum dual-bitmap 1 KiB page allocator, optional config-sized `.bss` `CONFIG_MINI_OS_SLAB_STATIC` (`0 B` when disabled), and standalone caller-owned `mini_os_slab_t` static slabs over linker-defined heap bounds |
| Port layer | ARM Cortex-M0/M0+/M3/M4/M7 pure `.S` port (`port.S`, zero inline asm in C): `PRIMASK`/`BASEPRI`, lazy/SMP FPU, D-Cache/I-Cache ops, SMP secondary core init, and MSP sentinel |
| Portability | Freestanding builtins for GCC/Clang with an ISO C11 `_Generic` IRQ-masked atomic fallback |

---

## 2. Scheduler

Core implementation: `lib/mini-os/src/schedule.c`.

### 2.1 Ready Bitmap, Per-Core SMP Runqueues, and Affinity

- **32 priority levels**, where **smaller numbers mean higher priority** (`0` = highest, `MINI_OS_PRIORITY - 1` = `31` = idle; RT-Thread style, opposite of FreeRTOS).
- **Per-core private scheduler state (`g_cpu_sched[MINI_OS_CPU_NUM]`)**: when `MINI_OS_SMP = 0`, `CPU_NUM = 1`; when `MINI_OS_SMP = 1` (`2..32` cores), each core owns an independent 32-bit priority bitmap, `ready_running_list[MINI_OS_PRIORITY]`, time wheel, per-core `dl_ready_list` / CBS bandwidth admission, and striped core lock (`s_sched_locks[core]`).
- **O(1) selection & time-slice skip**: `MINI_OS_CTZ` picks the highest ready level in O(1). Under `MINI_OS_TIME_SLICE = 1` (enabled automatically on SMP with uniform `MINI_OS_DEFAULT_TIME_SLICE = 5`), if a thread reaches quantum exhaustion with no peer ready at that priority (`next->next == list`), `mini_os_tick_slice_decrement()` replenishes its slice and skips the spurious PendSV switch.
- **Affinity & SMP load balancing**:
  - `mini_os_thread_create_affinity[_static]()` and `mini_os_thread_set_affinity()` restrict runnable placement to `cpu_mask & MINI_OS_CPU_AFFINITY_ALL`.
  - Newly woken/created threads select the least-loaded allowed core via `mini_os_schedule_pick_core()`; idle cores steal work from busy peers via `mini_os_schedule_idle_pull()` (respecting `cpu_affinity`, `MINI_OS_SMP_MIGRATE_COOLDOWN_TICKS` anti-pingpong cooldown, and `MINI_OS_SMP_DL_MIGRATE_THRESHOLD_PCT` minimum admitted bandwidth for `SCHED_DEADLINE` tasks).
  - Setting `MINI_OS_SMP_PER_CORE_SYSTICK = 1` (default) lets secondary cores run local SysTick timers; setting `0` drives secondary ticks from Core 0 via `MINI_OS_IPI_OP_TICK`.

### 2.2 Thread Time Wheel

Thread delays and synchronization timeouts share `s_wheel[MINI_OS_TICK_WHEEL]`, selectable at compile time via `MINI_OS_TICK_WHEEL_OPT` (default `1`):

- **Optimized 31-slot Mersenne prime wheel (`MINI_OS_TICK_WHEEL_OPT = 1`, default)**:
  - Uses `31` (`2^5 - 1`) slots with division-free `mini_os_wheel_mod31()`, a single-word 31-bit occupancy bitmap (`s_wheel_bitmap`), and a contiguous `s_wheel_min_expire[31]` cache so empty or non-due revolutions exit SysTick in O(1) without dereferencing list nodes or writing `round--` counters.
  - Stores unsigned 32-bit `expire_tick` in ascending order per bucket (with O(1) empty, head, and tail fast paths) for ISR early exit, and exposes `mini_os_tickless_next_delta()` + `mini_os_tickless_step()` for O(1) multi-revolution Tickless sleep.
- **Classic power-of-two wheel (`MINI_OS_TICK_WHEEL_OPT = 0`)**:
  - Uses `MINI_OS_TICK_WHEEL` slots (default `32`): `slot = (current + ticks) & MASK`, `round = (ticks - 1) >> CTZ(WHEEL)` with unsorted O(1) tail insertion for minimum `.bss` and maximum raw IPC timeout-cancel churn throughput.
- **Dual-node parking**: `mini_os_sync_wait_park()` links `wait_node` onto the sync object's wait list and `list_node` onto the time wheel; waking unlinks both to prevent double wake-ups.
- **SysTick order**: mask IRQs → advance tick & expire thread wheel → decrement time slice (if `MINI_OS_TIME_SLICE`) → advance timer wheel (if `MINI_OS_TIMER`) → call `mini_os_schedule_yield_isr()`. **The trailing `yield_isr()` call is mandatory**: expiring a wait only moves the thread to a ready list, and Cortex-M exception return does not reschedule unless PendSV is explicitly pended.

### 2.3 Exception Priorities and Context Switch

| Exception | Priority | Role |
| :--- | :--- | :--- |
| PendSV | `0xFF` (lowest) | Context switch (`port.S`, Thread mode on PSP, privileged or `nPRIV=1` when sandboxed) |
| SysTick | `0xFE` | Tick processing (thread wheel, time slice, timer wheel) |
| SVC | Vector | Controlled privilege elevation (`MINI_OS_SVC_RAISE_PRIVILEGE = 0xFE` from `.mini_os_syscalls`) and user `g_svc_cb` dispatch |
| MemManage | Fault | (`MINI_OS_MPU = 1`) Terminates offending unprivileged thread via `memmanage_handler()` / `mini_os_mpu_memmanage_c()` without halting the kernel |

- **ISR wake-ups never switch context inline**: `mini_os_schedule_yield_isr()` checks the ready state and pends PendSV (tail-chained on exception exit) only when preemption is needed. Every ISR wake path—including `mini_os_systick_handler()`, `timer.c`, `ipi.c`, and all `*_isr` APIs (`mini_yield_from_isr()`)—must call it explicitly.
- **PSP transition via `EXC_RETURN`**: `mini_os_schedule_start()` stays on MSP so the first PendSV stacks onto a valid MSP. Before returning, `pendsv_handler` selects Thread mode on PSP (`EXC_RETURN`) and applies `thread->is_unprivileged` (`CONTROL.nPRIV`), letting hardware update `CONTROL.SPSEL` atomically without exposing the initial `PSP = 0` marker.

### 2.4 System Threads and Constructor Order

| Entity | Priority | Notes |
| :--- | :--- | :--- |
| Idle thread | `MINI_OS_PRIORITY - 1` (31) | Lowest priority (`0..31` valid); reaps detached corpses, pulls SMP work when idle, and checks per-core MSP sentinels |
| `SOFT` timer thread | `MINI_OS_PRIORITY - 2` (30) | One step above idle so priority-based lookups never land in the idle loop; spawned lazily |
| Workqueue worker(s) | `MINI_OS_WORKQUEUE_TASK_PRIORITY` (`1`) | Per-core bottom-half worker threads pinned 1:1 (`MINI_OS_WORKQUEUE`) |
| FPU enable | ctor `101` | Enables CP10/CP11 (and disables SMP lazy stacking when `MINI_OS_SMP = 1`) before any FP instruction |
| CPUID probe | ctor `102` | Verifies Cortex-M part number before threads are created (§6.2) |
| Stack sentinel | ctor `103` | Plants `MINI_OS_STACK_MAGIC` at `__mini_os_heap_end` (§6.3) |
| Idle thread init | ctor `105` | Initializes per-core idle TCBs and stacks |
| Name registries | ctor `110–112` | Thread, semaphore, and mutex registries (`MINI_OS_FIND_BY_NAME`) |
| Timer module init | ctor `113` | Initializes software timer wheel (`MINI_OS_TIMER`) |

### 2.5 Deadline Scheduling (Optional)

Two independent switches—both `0` (off) by default—add deadline scheduling. When both are disabled, all `dl_*` fields, lists, and CBS arithmetic compile out completely:

| Switch | Capability | Default |
| :--- | :--- | :--- |
| `MINI_OS_THREAD_EDF` | Same-priority earliest-deadline-first ordering for ordinary threads | `0` |
| `MINI_OS_THREAD_DEADLINE` | Global `SCHED_DEADLINE` class (EDF + CBS + GRUB reclaiming + miss/throttle/finish tracking) | `0` |

**A. Same-Priority EDF (`MINI_OS_THREAD_EDF`)**

- `mini_os_thread_set_deadline(thread, deadline)` sets or clears (`deadline = 0`) a relative deadline in ticks (stored as an absolute tick) on an ordinary thread.
- The thread stays at its assigned priority level, queued ahead of non-EDF peers in earliest-deadline order.
- Same-priority rotation and time-slice preemption (`mini_os_tick_slice_decrement`) are skipped while an EDF/DL thread leads; no budget or admission control is applied.

**B. `SCHED_DEADLINE` Class (`MINI_OS_THREAD_DEADLINE`, Linux-like)**

- **Creation and admission**: `mini_os_deadline_thread_create(_static)(name, stack_size, deadline, period, runtime, entry, param)` (`dl_period` is a full `mini_os_tick_t`) requires **`0 < runtime <= deadline <= period`** (otherwise returning `MINI_OS_NULL`, or `MINI_OS_ERR_INVAL` from `set_bandwidth`) and enforces global bandwidth admission **`Σ runtime/period <= 95%`** (returning `MINI_OS_NULL` / `MINI_OS_ERR_BUSY` on overflow; released on exit or delete).
- **Scheduling class**: `SCHED_DEADLINE` sits above all 32 fixed priorities on a dedicated global EDF list (`s_dl_ready_list`) outside `g_priority`. DL tasks carry placeholder `priority = 0` (highest) solely so mutex priority inheritance can boost lower-priority lock holders. Job deadlines are fixed (`now + deadline` at creation, advancing by `dl_period` per period—never dynamically postponed).
- **CBS budget and GRUB reclaiming**: `runtime` is the per-period budget. When other DL tasks are blocked (non-contending), a running DL task consumes budget at rate `running_bw / this_bw` (`this_bw` = admitted sum, `running_bw` = contending sum) using a `1/2^20` fixed-point accumulator (`dl_budget_frac`). Exhausting the budget increments `dl_throttle_count`, unlinks the task from `s_dl_ready_list`, and parks it on the thread time wheel until its absolute deadline.
- **Non-deferrable deadlines, replenishment, and miss accounting**: Blocking time counts against the deadline—waking before the deadline keeps residual budget, while waking past it refreshes a new job. Because GRUB reclaiming can leave residual budget at the deadline, every period boundary unconditionally starts a new job (`deadline += period`, budget refilled via `mini_os_dl_replenish_due`). Each tick sweeps `s_dl_all_list` (every live DL task, `+8 B` per TCB, `O(N_dl)` per tick, independent of `MINI_OS_TIMER`): any task—runnable, throttled, or parked—that reaches its deadline without calling `mini_os_deadline_job_finish()` increments `dl_miss_count` (hence every throttle also implies a miss) and invokes the optional `mini_os_dl_miss_hook_set(hook, param)` callback in SysTick ISR context (must be short and non-blocking).
- **Explicit job completion**: A DL task **must** end each job with `mini_os_deadline_job_finish()` and **must never** pace periods with `mini_os_thread_delay_*()`. If called before the deadline, it increments `dl_finish_count`, runs the thread-context `mini_os_dl_finish_hook_set()` callback, and blocks on a per-task binary activation semaphore until the time wheel (or an early `give`) releases the next job at the period boundary; if called past the deadline, it records a miss instead.
- **Counters, bandwidth updates, and lifecycle**:
  - Per-thread counters are read via `mini_os_thread_get_dl_miss_count()`, `_get_dl_finish_count()`, and `_get_dl_throttle_count()`.
  - `mini_os_deadline_thread_set_bandwidth(thread, runtime, period)` is permitted only while `BLOCKED` or `SUSPENDED` (`0` keeps the existing field), re-validates the 95% cap with rollback on failure, and applies at the next job without altering the current deadline.
  - `mini_os_thread_delete(_static)` frees the activation semaphore and bandwidth share; `suspend` freezes remaining time to the deadline in `resume_time` and `resume` restores it.

### 2.6 Single-Core Low-Power Sleep (`MINI_OS_TICKLESS_IDLE`, Optional)

When `MINI_OS_SMP == 0` and `MINI_OS_TICK_WHEEL_OPT == 1`, setting `MINI_OS_TICKLESS_IDLE = 1` (`0` by default) enables zero-config single-core Tickless Idle inside `mini_os_thread_idle_hook()` via `mini_os_tickless_idle_sleep()` (`inc/schedule.h`, `src/schedule.c`):

- **Automatic built-in Cortex-M SysTick Tickless WFI**: Under a `PRIMASK = 1` critical guard (`mini_os_primask_save()` / `mini_os_primask_restore()` in `port.S`, so wakeup suppression works identically even when `MINI_OS_IRQ_USE_BASEPRI = 1`), the idle loop verifies `runnable_count == 0`, no ready `SCHED_DEADLINE` threads, and no pending `PendSV`, then queries `mini_os_tickless_next_delta()` across the thread wheel, software `timer` wheel, and `dl_all_list` periodic deadlines. If the span meets `MINI_OS_TICKLESS_MIN_TICKS` (default `2`, capped to hardware 24-bit SysTick capacity `0x00FFFFFF / reload_1tick` and optional `MINI_OS_TICKLESS_MAX_TICKS`), SysTick pauses cleanly, checks rollover boundary races (`COUNTFLAG` / `PENDSTSET`), compensates sub-tick carryover cycles (`s_subtick_cycles`) plus optional `MINI_OS_TICKLESS_STOP_COMP_CYCLES`, reprograms SysTick for a one-shot wakeup, and executes `mini_os_sleep_wfi()` (`dsb; wfi; isb` in `port.S`). On expiry or early external IRQ wakeup, elapsed ticks and fractional residual cycles are computed, periodic SysTick is restored, and kernel ticks advance via `s_tickless_pending_ticks` + `SCB->ICSR.PENDSTSET` so `mini_os_tickless_step()` and `HARD` timer callbacks run in genuine `SysTick` Handler mode (`mini_os_port_in_isr() == TRUE`) right after `mini_os_lp_exit_sleep()` restores clocks.
- **Board deep-sleep / Stop-mode hooks**: Boards can override weak `mini_os_lp_enter_sleep()` / `mini_os_lp_exit_sleep()` or register runtime callbacks via `mini_os_lp_set_ops(ops)`:
  - `MINI_OS_LP_SLEEP_FALLBACK`: fall through to the built-in Cortex-M SysTick Tickless WFI path.
  - `MINI_OS_LP_SLEEP_HANDLED`: board hook entered a deeper low-power mode (e.g., LPTIM/RTC-backed Stop) and wrote `*out_elapsed_ticks`.
  - `MINI_OS_LP_SLEEP_ABORT`: veto tick suppression and execute a normal `WFI`.
  - `mini_os_lp_exit_sleep(elapsed_ticks)` always runs with `PRIMASK = 1` **before** `mini_os_tickless_step()` is pended so PLLs and peripheral clocks recover ahead of `HARD` timers and woken threads.
- **ISR-safe driver wake locks & statistics**: Drivers holding active DMA/UART transfers call `mini_os_lp_wake_lock()` / `mini_os_lp_wake_unlock()` (and `mini_os_lp_wake_lock_count()`); any active lock forces plain `WFI` without suppressing ticks (collapsing to inline no-ops when `MINI_OS_TICKLESS_IDLE == 0`). Runtime counters (`tickless_entries`, `custom_entries`, `wfi_fallbacks`, `early_wakeups`, `total_slept_ticks`) are inspected and cleared via `mini_os_lp_get_stats()` and `mini_os_lp_reset_stats()`.
- **Idle stack sizing**: `MINI_OS_DEFAULT_IDLE_STACK_SIZE` automatically defaults to `512` B when `MINI_OS_TICKLESS_IDLE = 1` (vs `256` B when off) to accommodate `mini_os_lp_*` hooks and sleep state cleanly.

---

## 3. Threads and Synchronization Primitives

### 3.1 Threads (`thread.c`)

- **Dynamic and static creation / teardown**: `mini_os_thread_create()` allocates the TCB and stack from the kernel heap; `mini_os_thread_create_static()` uses caller-provided storage. Both `mini_os_thread_delete()` and `mini_os_thread_delete_static()` force-release held mutexes (`kill_held`) and drop in-flight sync references (`mini_os_wait_ref_t`); `delete_static` validates the caller buffers, handles both live threads and terminated corpses, and zeros the caller-owned TCB and stack so the storage can be reused immediately.
- **Suspend and resume**: `mini_os_thread_suspend()` freezes the remaining ticks of a plain thread delay so `mini_os_thread_resume()` sleeps for the residual duration; suspending a thread blocked on a synchronization object cancels that wait instead.
- **Cleanup callback**: `mini_os_thread_set_cleanup()` registers a per-thread callback invoked inside `mini_os_thread_exit()` (both on normal entry return and explicit `exit`).
- **Optional detach / join (`MINI_OS_THREAD_DETACH`)**: off by default, every thread runs detached and the idle reaper reclaims terminated dynamic TCBs/stacks automatically. When enabled, `mini_os_thread_set_joinable()`, `mini_os_thread_join()`, and `mini_os_thread_detach()` manage corpse lifetime: a joinable state (or active `join`) pins the terminated TCB and `exit_retval` until collected or detached, after which the idle thread reaps it.

### 3.2 Semaphore (`semaphore.c`)

- Counting and binary semaphores share one implementation, with `mini_os_semaphore_give_isr()` for ISR signaling.
- Destroying a semaphore wakes parked takers with `MINI_OS_ERR_DEAD` (matching queues and event groups) so callers can distinguish object destruction from `MINI_OS_ERR_TIMEOUT`.

### 3.3 Mutex (`mutex.c`) — Priority and Deadline Inheritance

`mini-os` tracks inheritance per owner thread:

- **Priority inheritance**: locking records `base_priority` and links `mutex->hold_node` into the owner's `hold_list`; effective priority is `min(base_priority, highest waiter priority across held mutexes)`.
- **Deadline inheritance (`MINI_OS_THREAD_EDF` / `MINI_OS_THREAD_DEADLINE`)**: the owner tracks the earliest waiter deadline in `dl_deadline_inherit` without modifying its own `dl_deadline_time` (preserving CBS accounting), ordering at `min(dl_deadline_time, dl_deadline_inherit)`.
- **DL class promotion (`MINI_OS_THREAD_DEADLINE`)**: because `SCHED_DEADLINE` outranks all 32 fixed priorities, an ordinary owner with `dl_deadline_inherit != 0` is temporarily queued on `s_dl_ready_list` (`mini_os_dl_scheduled()`) without a CBS reservation (never throttled or replenished).
- **Chained propagation and rollback**: priority and deadline boosts walk `wait_mutex` pointers up to `MINI_OS_MUTEX_PI_CHAIN_MAX` hops (bounding wait cycles); `mini_os_thread_set_priority()` and `mini_os_thread_set_deadline()` recompute effective values against `hold_list`.
- **Immediate cross-core PI preemption (`MINI_OS_SMP = 1`)**: when propagation boosts a `READY` or `RUNNING` owner residing on another core (or remote `mini_os_thread_set_priority()` / `mini_os_thread_set_deadline()` relinks a remote runnable thread), `mini_os_thread_sched_attrs_apply()` triggers `mini_os_schedule_preempt_core(target_core)` after dropping scheduler locks so the remote core receives `MINI_OS_IPI_OP_RESCHED` and preempts any intermediate-priority thread immediately rather than waiting up to one tick.
- **Structure and deletion**: embeds a binary semaphore with optional recursion (`is_recursive` + depth); `mini_os_mutex_delete()` wakes waiters as timeout-equivalent and clears their `wait_mutex` pointers.

### 3.4 Event Object (`event.c`, Optional)

- **Standalone bitmap object, not a per-TCB slot**: any task or ISR can set bits on the same object and multiple waiters can park on it. A parked waiter publishes its mask in `mini_os_thread::wait_mask`, so callers need no waiter record; a thread can park on one event object at a time, like any other sync object.
- **Two bitmaps, separate writers**: `event` is the trigger/state bitmap, written by `set()` / `set_isr()` / `set_all()` (and the give aliases), by `clear()`, and by `wait()` when auto-clear is on. `registered_bits` caches the union of the parked waiter masks and is written only by `wait()` (folded in before parking, rebuilt from the wait list on return), so bits nobody waits for stay latched until a waiter registers them and an unmatched producer skips the wait-list scan in O(1).
- **Snapshot consumption**: a successful `wait` consumes every bit in `event & mask` in one call and returns the matched set, so a multi-bit set arrives as a single snapshot. Bit `0` is the highest priority: scan the result with `MINI_OS_CTZ` to handle events in order. With `set_auto_clear(false)` the object degrades to a plain state flag word (bits retained, repeated waits keep succeeding).
- **Match modes**: `MINI_OS_EVENT_OR_TYPE` wakes on any bit of the mask, `MINI_OS_EVENT_WHOLE_TYPE` requires all of them (and `set` replaces the whole bitmap in WHOLE mode).
- **API**: `mini_os_event_create()` / `_create_static()` / `_delete()` / `_delete_static()` / `_enable_kill()`, `mini_os_event_set()` / `_set_isr()` / `_set_all()`, `mini_os_event_get()` / `_clear()` / `_set_auto_clear()`, `mini_os_event_wait()`. Notification-style inline aliases: `give`, `give_isr`, `give_all`, `take`, `take_all`, `try_take` — they target OR-mode objects (on a WHOLE object `give` replaces the bitmap). `set_isr` / `give_isr` never switch context directly; call `mini_os_schedule_yield_isr()` before leaving the ISR.
- **Lifecycle**: reference-counted like the other primitives (an in-flight call or a parked waiter rejects deletion with `MINI_OS_ERR_REJECT` unless `kill` is armed). With kill armed, parked waiters wake with `MINI_OS_ERR_DEAD` and clear their `wait_mask`.
- Controlled by `MINI_OS_EVENT` (off by default; when disabled, `src/event.c` is excluded from the build).

### 3.5 SMP Concurrency: Why Priority-Based Mutual Exclusion Fails

Relying on **thread priorities, equal-priority non-preemption, or raw local interrupt masking (`cpsid i` / `__disable_irq()`) for mutual exclusion** ("priority mutual exclusion") is **fundamentally broken on SMP multi-core (`MINI_OS_SMP = 1`)**:

- **True parallel execution across cores**: Threads at different priorities execute simultaneously on distinct CPU cores, so a higher priority never blocks a peer running on another core from touching shared state.
- **SMP defaults time-slicing on**: `MINI_OS_TIME_SLICE` is forced on automatically under `MINI_OS_SMP = 1` (default quantum `5`), so equal-priority threads rotate preemptively as well.
- **Local IRQ masking stops only the current core**: `mini_os_irq_save()` / `cpsid i` only blocks interrupts on one CPU; concurrent writers on other cores bypass it completely.

**Required patterns:**

- **All new or portable multi-core code**: Use explicit synchronization primitives — `mini_os_mutex_*`, `mini_os_semaphore_*`, `mini_os_spinlock_*` (`inc/critical.h`), `MINI_OS_ENTER_CRITICAL()` / `MINI_OS_ENTER_CRITICAL_STRICT()`, `mini_os_queue_*` / `mini_os_mbox_*` / `mini_os_topic_*`, or `MINI_OS_ATOMIC_*` (`inc/redef.h`).
- **Unmodified legacy single-core (UP) code**: If a legacy module structurally assumes single-core non-preemptive priority ordering between a fixed group of threads without locks, keep that code unmodified by pinning those cooperating threads to **the same single core** via `mini_os_thread_create_affinity[_static]()` or `mini_os_thread_set_affinity()` (e.g. mask `(1u << 0)`) and disabling time-slicing on them via `mini_os_thread_set_timeslice(thread, 0u)` (still replace any raw `cpsid i` sharing data with external ISRs/cores with `MINI_OS_ENTER_CRITICAL[_STRICT]()`).

### 3.6 Object Whitelist (`permission.c`), Guarded IPC (`topic.c` / `mbox.c`), IPI & Workqueue

- **Per-object thread whitelist (`MINI_OS_PERMISSION`)**:
  - Attaches an optional `mini_os_permission_t` descriptor (`mini_os_permission_enable[_static]()`) to `mini_os_obj_t`. Without enabling, existing primitives execute with zero access checks; once enabled, access defaults to deny-all and checks `MINI_OS_PERM_READ` / `MINI_OS_PERM_WRITE` / `MINI_OS_PERM_RW` against both TCB pointer and monotonic `thread_uid` (preventing TCB address reuse spoofing).
  - Supports runtime `add()`, `remove()` (immediately evicts parked waiters with `MINI_OS_ERR_PERM`), `clear()`, `set_isr_allowed()`, and permanent `seal()`.
  - Single global `mini_os_permission_set_verify_hook()` computes/verifies digests (e.g. FNV-1a, hardware CRC, or SHA-256 up to `MINI_OS_PERMISSION_DIGEST_SIZE`) in thread context with interrupts enabled.
- **One-to-many state `topic` (`inc/topic.h`)**: broadcasts fixed-size snapshots (`publish[_isr]()`, `read[_cursor]()`, `peek()`, `recover()`) with per-subscriber unread sequence cursors and tamper latching (`MINI_OS_ERR_CORRUPT`).
- **Zero-copy ownership `mbox` (`inc/mbox.h`)**: transfers exclusive buffer ownership across `FREE -> FILLING -> PENDING -> CLAIMED -> FREE` (`acquire_send()` -> `post()` -> `claim()` -> `release()`, plus `recover()`), revoking sender access on `post()`, checking read-only `const`-cast mutations on `release()`, and automatically recovering dead holders (`FILLING` / `CLAIMED`) if a thread exits or faults.
- **Cross-core IPI (`inc/ipi.h`) & lock-free per-core workqueue (`inc/workqueue.h`, `MINI_OS_WORKQUEUE`)**:
  - `mini_os_ipi_send()` ORs coalesced `MINI_OS_IPI_OP_*` flags into target `pending_mask`; `mini_os_ipi_send_msg()` enqueues payload structs onto a lock-free MPSC stack drained by `mini_os_ipi_handler()`.
  - Each core owns a lock-free MPSC bottom-half workqueue with CLZ descending priority bitmap + per-priority FIFO + `RERUN` resubmission coalescing (`mini_os_work_bind[_core]()`, `mini_os_work_submit[_core]()`, `MINI_OS_WORK_CORE_ANY`). Under `mini_tree`, enabling `CONFIG_BH_WORK_QUEUE` auto-selects `CONFIG_MINI_OS_WORKQUEUE` and `bh/work_queue.h` forwards inline.

---

## 4. Timers

Implementation: `lib/mini-os/src/timer.c`. Timers run on an **independent timer wheel** (`s_timer_wheel`, no TCB dependency), decoupled from the thread wheel in §2.2:

| Type | Callback Context | Notes |
| :--- | :--- | :--- |
| `HARD` | Tick / ISR context | Must be brief and non-blocking (see [fast_path.md](../../../docs/en/fast_path.md)) |
| `SOFT` | Dedicated service thread | Expired timers queue onto `s_soft_pending` |

- **Service thread**: uses a static TCB and stack (`MINI_OS_TIMER_THREAD_STACK_SIZE`, default 512 B) at priority `MINI_OS_PRIORITY - 2`, spawned lazily on the first `SOFT` timer start after the scheduler is up.
- **Wheel-insertion and policies**: timers are re-armed (periodic) or disarmed (one-shot) **before** invoking the callback so self-stop/delete inside the callback is safe. Under `MINI_OS_TICK_WHEEL_OPT = 1`, `s_timer_wheel` uses 31 Mersenne prime slots sorted by ascending `expire_tick` and adds `mini_os_timer_create_phased[_static]()` (`init_delay` vs `period` + startup phase scatter), `mini_os_timer_create_defer[_static]()` (`+1..N` slot deferral when bucket load reaches `MINI_OS_TIMER_DEFER_THRESHOLD`), `mini_os_timer_create_coalesce[_static]()` (`SOFT` wakeup snapping for Tickless low power), and `mini_os_timer_next_expire_delta()` / `mini_os_timer_tick_advance()`.

---

## 5. Memory Management

Implementation: `lib/mini-os/src/memory.c` and `inc/mem_heap.h`.

- **Heap allocator**: O(1) 23-bin segregated free lists (`bin_bitmap` + `free_bins[23]`) with compact **8-byte allocated block headers** (`size+flags` + `magic`; when free, the doubly-linked list node lives at payload offset `+0` and the 4-byte boundary footer sits at payload end, requiring min payload 16 B on 32-bit), block splitting (when remainder ≥ 8 B header + min payload), O(1) neighbor coalescing on `free`, incremental O(1) `free_size` tracking, high-end power-of-2 aligned allocation (`mini_os_memory_alloc_aligned()` / `mini_os_malloc_aligned()`, placing high-alignment DMA buffers at the top of free blocks via `ALIGN_DOWN` so low free memory stays contiguous without prefix holes, freed cleanly via `mini_os_free()`), and dual-magic corruption/double-free detection (`0xA5A5A5A5` allocated, `0x5A5A5A5A` free).
- **Linker-defined region**: `lib/mini-os/mini-os-heap.ld` defines `__mini_os_heap_start` and `__mini_os_heap_end` between `.bss` and the MSP stack, so **the heap does not inflate `.bss`** (unlike FreeRTOS `ucHeap` or RT-Thread `rtt_heap`).
- **Dynamic 16 B-quantum bitmap zone (`CONFIG_OPEN_SLAB`)**: replaces fixed size-class dynamic slabs; zero upfront pre-carving (`0 B` reserved at init). Borrows 1 KiB (`64 × 16 B` quantums) pages on demand from the high end of freelist blocks (`1..MINI_OS_OPEN_BM_MAX_BYTES`, default `128 B` = `1..8` quantums), tracks all mixed sizes in two 64-bit bitmaps (`busy_bm` + `end_bm`) with SWAR O(log k) contiguous bit-run finding and 4 tightest-fit availability buckets (`max_run` `1`, `2..3`, `4..7`, `≥ 8`), bypasses non-bitmap `free()` calls in O(1) via a 64-bit bloom mask, rejects double-frees / interior pointers / metadata addresses, and immediately returns emptied pages to the freelist for physical coalescing. Can coexist orthogonally with `CONFIG_MINI_OS_SLAB_STATIC`.
- **Static slab options (`CONFIG_MINI_OS_SLAB_STATIC` & standalone `mini_os_slab_t`)**:
  - `CONFIG_MINI_OS_SLAB_STATIC`: completely compiled out (`0 B` `.bss`) unless enabled. When enabled, provisions a built-in `.bss` array (`CONFIG_MINI_OS_SLAB_STATIC_SIZE`, defaulting to `MINI_OS_SLAB_CLASS_COUNT × 1024 B`, i.e. `5 KiB` or `6 KiB` with `CONFIG_MINI_OS_SLAB_512`) and automatically routes small `mini_os_malloc()` / `mini_os_free()` requests (`16..MINI_OS_SLAB_MAX_BYTES`) without manual initialization, falling back to the dynamic heap when full.
  - Standalone `mini_os_slab_t` API (`mini_os_slab_init()` / `deinit()` / `alloc[_isr]()` / `free[_isr]()` / `used()` / `peak()` / `reset_peak()`): lets applications build independent static slabs over caller-supplied buffers (`slot_size == 0` for multi-class pages or `slot_size > 0` for uniform fixed-size slots) even when `CONFIG_MINI_OS_SLAB_STATIC` is off, and strips cleanly with `--gc-sections` when uncalled.
  - Benchmark data & object footprints across modes: see [memory_benchmark.md](memory_benchmark.md).
- **Standalone bare-metal reuse & SMP/ISR safety**: `memory.c` has no scheduler dependency and can back bare-metal `mini_malloc`/`mini_calloc`/`mini_free` via `CONFIG_OS_BARE_MINI_OS_MEM`, initializing lazily on first allocation (`mini_os_heap_ensure_init()`). Pool and heap lists use `mini_os_lock_enter/exit` (collapsing to `mini_os_irq_save/restore` on single-core, and SMP IRQ-masked spinlocks under `MINI_OS_SMP = 1`), safe from ISRs once initialized in startup/thread context.
- **Optional diagnostics (`MINI_OS_MEM_DEBUG` & `MINI_OS_MEM_TRACE`, both default `0`)**:
  - `MINI_OS_MEM_DEBUG`: enables on-demand physical-segment, bin-link, boundary-footer, magic, bitmap, and accounting verification (`mini_os_memory_check()` / `mini_os_memory_check_ex()`, `mini_os_slab_check()`, `mini_os_heap_check()`) plus optional 8-byte tail canary overrun checks (`MINI_OS_MEM_DEBUG_TAIL`, caught on `free` and `check` with `MINI_OS_ERR_CORRUPT`). Compiled out (`MINI_OS_ERR_NOTSUPP`) when `0`.
  - `MINI_OS_MEM_TRACE`: enables a non-intrusive open-addressed allocation trace table (`mini_os_mem_trace_find()`, `mini_os_mem_trace_dump()`, `mini_os_mem_trace_stats_get()`, `mini_os_mem_trace_reset()`) recording direct caller `LR`, Cortex-M stack return PCs (`mini_os_port_backtrace()`), owner thread, tick, and size via weak hooks (`0 B` `.bss`/`.text` and zero scheduler coupling when off).

---

## 6. Port Layer

Location: `lib/mini-os/arch/arm/cortex-m/port/` (`port.c` and `port.S`; `arch/risc-v/port/` is an unimplemented stub).

### 6.1 SVC Dispatch

- `g_svc_cb` and `g_svc_arg` are non-static globals read directly by `port.S` and configured via `mini_os_svc_set_callback()`.
- `mini_os_svc_get_num()` extracts the 8-bit immediate from the stacked PC (`[pc - 2] = 0xDF`, `[pc - 1] = imm8`).

### 6.2 Fail-Fast CPUID Probe

Constructor `101` reads `SCB->CPUID` (`0xE000ED00`) bits `[15:4]` and halts immediately if the core does not match `MINI_OS_ARCH`:

| Part Number | Core |
| :--- | :--- |
| `0xC20` / `0xC60` | Cortex-M0 / M0+ (accepted together as ARMv6-M) |
| `0xC23` | Cortex-M3 |
| `0xC24` | Cortex-M4 |
| `0xC27` | Cortex-M7 |

### 6.3 FPU and MSP Stack Sentinel

- **FPU enable** (`MINI_OS_USE_FPU` on M4F/M7): constructor `100` enables full access to CP10/CP11 (`CPACR` + `dsb`/`isb`), and PendSV lazily saves/restores `s16–s31`.
- **MSP stack sentinel** (`MINI_OS_STACK_OVERFLOW_CHECK`, default off): constructor `102` writes `0x060815` at `__mini_os_heap_end`; the idle loop verifies it each pass and halts on corruption.

### 6.4 Critical Sections

Compile-time choice between `PRIMASK` (masks all maskable IRQs) and `BASEPRI` (M3/M4/M7; masks IRQs with NVIC priority ≥ `MINI_OS_IRQ_MAX_SYSCALL_PRIORITY`). Kernel and backend slot-pool critical sections use nestable `mini_os_irq_save/restore` or fine-grained `mini_os_smp_lock_t` locks. Application critical sections and spinlocks unify in `inc/critical.h` (`mini_os_spinlock_*` and `MINI_OS_ENTER_CRITICAL[_STRICT]()`): on single-core (`MINI_OS_SMP = 0`) they collapse to nestable IRQ masking, while under `MINI_OS_SMP = 1` they pair local IRQ masking with a same-core recursive atomic CAS lock across cores.

### 6.5 ARMv7-M Hardware MPU Sandbox (`MINI_OS_MPU`, M3/M4/M7 Only)

- **Mixed-privilege layout (`MPU_CTRL = ENABLE | PRIVDEFENA`)**: privileged threads and ISRs keep default background memory access, while unprivileged threads (`mini_os_thread_create_unprivileged[_static]()`, `CONTROL.nPRIV = 1`) see only:
  - **Region 0**: Flash RX (`.text`/`.rodata`, base/size configurable via `MINI_OS_MPU_FLASH_BASE` / `MINI_OS_MPU_FLASH_SIZE`).
  - **Region 1**: Optional shared window (`mini_os_mpu_set_shared_region()`), synchronized across SMP cores via `MINI_OS_IPI_OP_MPU_SYNC`.
  - **Region 2**: Power-of-2 aligned PSP stack (`RW + XN`).
  - **Regions 3..7**: Up to `MINI_OS_MPU_REGION_SLOTS` (default `5`) dynamic per-thread slots swapped on context switch (automatically opened/revoked around `mbox` `acquire_send` / `post` / `claim` / `release`).
- **Transparent `.mini_os_syscalls` `SVC` gate**: standard public thread, sync, `topic`, and `mbox` APIs dispatch transparently via `mini_os_syscall()` when `CONTROL.nPRIV == 1`. `svc_handler` checks that stacked `PC` lies within `[__mini_os_syscalls_start, __mini_os_syscalls_end)` before elevating privilege (`SVC #0xFE`), validates user pointers via `mini_os_mpu_ptr_accessible()`, and restores `nPRIV = 1` on exit.
- **Single-thread `MemManage` isolation**: `memmanage_handler` -> `mini_os_mpu_memmanage_c()` invokes any hook registered with `mini_os_mpu_set_fault_hook()` and terminates only the offending unprivileged thread via `mini_os_thread_fault_terminate()` while releasing held mutexes and dirty `mbox` buffers.

### 6.6 SMP Bringup, Cache & `port.S` Assembly Layer

- All assembly primitives live in `arch/arm/cortex-m/port/port.S` (zero inline asm in kernel C).
- Secondary cores initialize per-core FPU/MPU/sentinel state via `mini_os_schedule_start_secondary()` (`mini_os_port_core_id()`, weak SoC overrides when needed).
- When `MINI_OS_SMP = 1`, `mini_os_port_fpu_init()` disables lazy FPU stacking (`FPCCR.LSPEN = 0`, eager state save on `pendsv_handler`) so FP registers never remain stale across core migration. Set `MINI_OS_SMP_CACHE_COHERENT = 0` on non-coherent Cortex-M7 SMP chips to invoke `mini_os_dcache_ops()` on cross-core handoffs.

---

## 7. Configuration System

All options resolve through the three-tier chain in `inc/mini_config.h`:

1. `CONFIG_<NAME>` — Kconfig output (`config.h`)
2. `MINI_OS_<NAME>` — external `-D` or parent-project definition
3. Built-in default

> Feature switches are always defined as `1` or `0`; test them with `#if`, never `#ifdef`.

### Kconfig Options (`Kconfig.mini_tree`, `depends on OS_MINI_OS`)

| Option | Type / Default | Notes |
| :--- | :--- | :--- |
| `MINI_OS_PRIORITY` | `int` / `32` | Priority count (multiple of 8, max 32; smaller = higher) |
| `MINI_OS_DEFAULT_SYSTICK` | `int` / `1000` | Tick rate in Hz |
| `MINI_OS_CPU_CLOCK_HZ` | `int` / `72000000` | CPU clock in Hz for SysTick reload calculation |
| `MINI_OS_TICK_WHEEL_OPT` | `bool` / `y` | 31-slot Mersenne prime sorted `expire_tick` wheel + Tickless & policy APIs (`n` = classic pow2 `round` wheel) |
| `MINI_OS_TICKLESS_IDLE` (+ `_MIN_TICKS`, `_MAX_TICKS`, `_STOP_COMP_CYCLES`) | `bool` / `n` | Single-core automatic Tickless low-power WFI (`MINI_OS_SMP=0 && MINI_OS_TICK_WHEEL_OPT=1`; `MIN_TICKS=2`, `MAX_TICKS=0`, `STOP_COMP_CYCLES=0`) |
| `MINI_OS_TICK_WHEEL` | `int` / `32` | Thread/timer wheel slots when `MINI_OS_TICK_WHEEL_OPT=n` (power of two; fixed at `31` when `OPT=y`) |
| `MINI_OS_TIMER_DEFER_THRESHOLD` | `int` / `4` | Bucket load threshold triggering `+1` slot deferral in `DEFER` timers (`depends on MINI_OS_TICK_WHEEL_OPT`) |
| `MINI_OS_TIMER_SCATTER_MAX` | `int` / `31` | Default max startup phase-scatter window in ticks (`depends on MINI_OS_TICK_WHEEL_OPT`) |
| `MINI_OS_THREAD_MIN_STACK_SIZE` | `int` / `256` | Minimum thread stack size in bytes |
| `MINI_OS_DEFAULT_IDLE_STACK_SIZE` | `int` / `256` (`512` if Tickless) | Idle thread stack size in bytes |
| `MINI_OS_TIMER` | `bool` / `n` | Software timer module (`src/timer.c` and SysTick hook omitted when `n`) |
| `MINI_OS_TIMER_THREAD_STACK_SIZE` | `int` / `512` | `SOFT` timer thread stack (≥ min stack, 8-byte aligned; depends on `MINI_OS_TIMER`) |
| `MINI_OS_TIME_SLICE` (+ `_DEFAULT_TIME_SLICE`) | `bool` / `n` (`y` + `5` on SMP) | Same-priority round-robin time slicing (uniform default quantum when SMP is on) |
| `MINI_OS_EVENT` | `bool` / `n` | 32-bit bitmap event objects (`src/event.c` omitted when `n`) |
| `MINI_OS_THREAD_DETACH` | `bool` / `n` | Thread `detach`/`join` support (adds corpse fields to TCB) |
| `MINI_OS_THREAD_EDF` | `bool` / `n` | Same-priority EDF ordering (§2.5 A) |
| `MINI_OS_THREAD_DEADLINE` | `bool` / `n` | Global `SCHED_DEADLINE` class (§2.5 B) |
| `MINI_OS_MUTEX_PI_CHAIN_MAX` | `int` / `8` | Max mutex PI propagation hops / cycle guard (`1..32`) |
| `MINI_OS_FIND_BY_NAME` | `bool` / `n` | Name registries for threads, semaphores, and mutexes |
| `MINI_OS_LONG_TIME` | `bool` / `n` | 64-bit tick counter |
| `MINI_OS_STACK_OVERFLOW_CHECK` | `bool` / `n` | MSP stack sentinel (requires `mini-os-heap.ld`) |
| `MINI_OS_USE_FPU` | `bool` / `y` | FPU context save on CM4F/CM7 (eager when SMP is on) |
| `MINI_OS_PERMISSION` (+ `_DIGEST_SIZE`, `TOPIC/MBOX_NAME_LEN`) | `bool` / `n` | Per-object thread whitelist (`permission`), single global payload verify hook, `topic` pub-sub IPC, and zero-copy `mbox` IPC |
| `MINI_OS_MPU` (+ `_REGION_SLOTS`, `_FLASH_BASE/_SIZE`) | `bool` / `n` | ARMv7-M hardware MPU sandbox (`M3`/`M4`/`M7` only), `.mini_os_syscalls` `SVC` gate, and `MemManage` single-thread fault isolation |
| `MINI_OS_WORKQUEUE` (+ `_PRIO_LEVELS`, `_TASK_STACK_SIZE`, `_TASK_PRIORITY`) | `bool` / `n` | Per-core lock-free MPSC interrupt bottom-half workqueue (auto-selected by `BH_WORK_QUEUE` under `OS_MINI_OS`) |
| `MINI_OS_SMP` (+ `_CPU_NUM`, `_MIGRATE_COOLDOWN_TICKS`, `_DL_MIGRATE_THRESHOLD_PCT`) | `bool` / `n` | Symmetric multi-core scheduler (`CPU_NUM` `2..32`, idle pull, cooldown & DL threshold) |
| `MINI_OS_SMP_PER_CORE_SYSTICK` / `_CACHE_COHERENT` | `bool` / `y` | Secondary local SysTick (else Core 0 `IPI_OP_TICK`) and hardware D-cache coherency flag (`n` = M7 explicit flush/inv) |
| `MINI_OS_WAIT_LOCK_BUCKETS` | `int` / `16` | Power-of-2 static spinlock stripe count for waitlists & ACLs on SMP |
| `OPEN_SLAB` / `MINI_OS_OPEN_BM_MAX_BYTES` | `bool` / `n`, `int` / `128` | Dynamic 16 B-quantum dual-bitmap 1 KiB page zone (`1..MAX_BYTES`, zero upfront pre-carving) |
| `MINI_OS_SLAB_STATIC` / `_STATIC_SIZE` | `bool` / `n`, `int` / `5120` | Built-in `.bss` static slab (`0 B` when disabled; auto-sized and wired into `mini_os_malloc/free`, `6144` when `SLAB_512`) |
| `MINI_OS_MEM_DEBUG` / `_TAIL` | `bool` / `n` | On-demand physical/magic/bitmap integrity check & 8 B tail canary (`0 B` overhead when off) |
| `MINI_OS_MEM_TRACE` (`_CAP`, `_DEPTH`, `_FLASH_SIZE`) | `bool` / `n` (`128`, `4`, `0`) | Non-intrusive allocation caller PC backtrace & leak table (`0 B` `.bss` when off) |
| `ARCH` | *(derived)* | Core ID (`0`=M0/M0+, `1`=M3, `2`=M4, `3`=M7) derived from `PLATFORM_ARM_*`; **do not set manually** |

---

## 8. Integration with mini_tree

### 8.1 Selecting the Backend

Enable `CONFIG_OS_MINI_OS=y` via `menuconfig` (or `.config` + reconfigure):

- `depends on !PLATFORM_RISCV && !PLATFORM_ESP32` (Cortex-M port active today; `arch/risc-v/` port pending).
- `MINI_OS_EVENT`, `MINI_OS_TIMER`, `MINI_OS_PERMISSION`, and `MINI_OS_MPU` default to `n` and are not auto-selected; enable them explicitly when needed. `BH_WORK_QUEUE` automatically selects `MINI_OS_WORKQUEUE` when `OS_MINI_OS` is active.
- TinyUSB integrates cleanly via `board/include/tusb_os_custom.h` (see [usb_tusb_port.md](../../../docs/en/usb_tusb_port.md)).

### 8.2 Mandatory Board Wiring

| Hook | Requirement |
| :--- | :--- |
| `SysTick_Handler` | Forward to `mini_os_systick_handler()` |
| `PendSV_Handler` | Forward to `pendsv_handler()` (**lowercase**, defined in `port.S`; `MINI_OS_VEC_*` helpers in `board/include/os_vectors.h`) |
| `SVC_Handler` / `MemManage_Handler` | Forward to `svc_handler()` / `memmanage_handler()` when using SVC callbacks or `MINI_OS_MPU` |
| Linker script | Include `lib/mini-os/mini-os-heap.ld` for `__mini_os_heap_start` / `__mini_os_heap_end` (and `.mini_os_syscalls` when `MINI_OS_MPU=1`) |
| Startup code | Run `.init_array` constructors (standard on GCC/Clang) for kernel self-initialization; secondary SMP cores call `mini_os_schedule_start_secondary()` and route SoC IPI IRQ to `mini_os_ipi_handler()` |

### 8.3 Backend Shim Notes (`core/src/mini_backend_mini_os.c`)

| Topic | Behavior |
| :--- | :--- |
| Priorities | Native `mini-os` numbering kept (`0` = highest, opposite of FreeRTOS) |
| Error codes | `MINI_OS_ERR_*` matches `MINI_ERR_*` bit-for-bit; only `MINI_OS_ERR_AGAIN` maps to `MINI_ERR_TIMEOUT` |
| ISR wake-ups | `*_isr` calls never switch context directly; `mini_yield_from_isr()` calls `mini_os_schedule_yield_isr()` |
| Object pool | Static kernel objects backed by a `mini_slot` pool guarded by `mini_os_irq_save/restore` |
| Scheduler start | `mini_scheduler_start()` lazily initializes the scheduler, idle thread, and SysTick before starting |
| Pre-scheduler locks | Kernel mutexes reject locks while `current == NULL`; the shim treats pre-scheduler lock/unlock as no-ops so early `device_lock` works uniformly across backends |
| Scheduler freeze | `mini_sched_freeze()` masks interrupts (one-way freeze, matching `mini_backend_bare`) |

### 8.4 Build Integration

When `OS_BACKEND=MINI_OS`, `lib/CMakeLists.txt` adds `lib/mini-os`, which declares `project(mini-os C ASM)` directly and conditionally compiles `src/event.c`, `src/timer.c`, `src/permission.c` + `src/topic.c` + `src/mbox.c`, `src/mpu.c`, and `src/workqueue.c` from `.config` (`CONFIG_MINI_OS_EVENT=y`, `CONFIG_MINI_OS_TIMER=y`, `CONFIG_MINI_OS_PERMISSION=y`, `CONFIG_MINI_OS_MPU=y`, `CONFIG_MINI_OS_WORKQUEUE=y` / `CONFIG_BH_WORK_QUEUE=y`).

---

## 9. Measured Memory Footprint

Measured standalone kernel footprint with `arm-none-eabi-gcc 16.2.0` (`-std=c11 -Os -ffunction-sections -fdata-sections -fno-common`, linked with `-Wl,--gc-sections --specs=nano.specs --specs=nosys.specs -nostartfiles`, zero `printf`/`stdio` bloat). Sections are reported in bytes as `text / data / bss` (`Flash = text + data`, `Static RAM = data + bss`):

- **Minimal FW**: bare vector table + Reset startup + `mini_os_schedule_init()`, 1 worker thread, 1 mutex, `mini_os_schedule_start()` (plus `start_secondary()` under SMP).
- **Full Active FW**: exercises all enabled kernel subsystems (`thread`, `mutex`, `semaphore`, `queue`, `memory`, locks, and optional `event`, `timer`, `permission`, `topic`, `mbox`, `mpu`, `workqueue`, `EDF`/`SCHED_DEADLINE`).
- **Archive Sum (`libmini-os.a`)**: un-GC'd sum across all compiled kernel `.c`/`.S` objects for that configuration.
- **Heap outside `.bss`**: the kernel heap spans `__mini_os_heap_start`..`__mini_os_heap_end` via the linker script and adds `0 B` to static `.bss`. *(For the earlier 4-backend `mini_tree` integration benchmark, see [memory_footprint.md](../../../docs/en/memory_footprint.md) §4.)*

### 9.1 Cross-Architecture & SMP Build Matrix (vs `HEAD` Pre-Wave-1/2 Baseline `5e9ee3c`)

| Build Profile | Archive (`libmini-os.a`) `text / data / bss` | Minimal FW `text / data / bss` | Full Active FW `text / data / bss` | Full Flash / Static RAM | Wave 1+2 Δ vs `5e9ee3c` (Full `Flash / RAM`) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `M0 UP` Minimal (`TICK_WHEEL_OPT=0`, core only) | `12199 / 8 / 958` | `6004 / 8 / 960` | `6964 / 8 / 960` | `6,972 B / 968 B` | `+704 B / +176 B` |
| `M0 UP` Default Core (`TICK_WHEEL_OPT=1`, core only) | `12987 / 8 / 1086` | `6716 / 8 / 1088` | `7676 / 8 / 1088` | `7,684 B / 1,096 B` | `+912 B / +176 B` |
| `M3 UP` Full (`MPU=0`, all SW features) | `31811 / 32 / 2641` | `11420 / 32 / 1692` | `21240 / 32 / 2668` | `21,272 B / 2,700 B` | `+1,764 B / +220 B` |
| `M4F UP` Full + MPU (all features) | `36605 / 40 / 2794` | `20944 / 40 / 1736` | `25668 / 40 / 2824` | `25,708 B / 2,864 B` | `+2,444 B / +236 B` |
| `M7 UP` Minimal Core (optional features `0`) | `12681 / 12 / 1086` | `6620 / 12 / 1088` | `7544 / 12 / 1088` | `7,556 B / 1,100 B` | `+776 B / +176 B` |
| `M7 UP` Full + MPU (all features; QEMU suite config) | `37011 / 40 / 2794` | `21352 / 40 / 1736` | `26080 / 40 / 2824` | `26,120 B / 2,864 B` | `+2,460 B / +236 B` |
| `M7 SMP` 2-Core Minimal (optional features `0`) | `16747 / 12 / 2186` | `9728 / 12 / 2104` | `10676 / 12 / 2104` | `10,688 B / 2,116 B` | `+912 B / +172 B` |
| `M7 SMP` 2-Core Full + MPU (coherent) | `42799 / 40 / 4119` | `25568 / 40 / 3204` | `30576 / 40 / 4128` | `30,616 B / 4,168 B` | `+2,640 B / +244 B` |
| `M7 SMP` 4-Core Full + MPU (coherent; Renode config) | `42759 / 40 / 5913` | `25500 / 40 / 4988` | `30508 / 40 / 5912` | `30,548 B / 5,952 B` | `+2,640 B / +252 B` |
| `M7 SMP` 4-Core Full + MPU (`SMP_CACHE_COHERENT=0`) | `43047 / 40 / 5913` | `25720 / 40 / 4988` | `30728 / 40 / 5912` | `30,768 B / 5,952 B` | `+2,652 B / +252 B` |

Key scaling takeaways:

- **Minimal UP floor**: a pure Cortex-M0 kernel core stays at **`~6.0 KB` Flash / `968 B` Static RAM** (`TICK_WHEEL_OPT=0`) or **`~6.7 KB` Flash / `1,096 B` Static RAM** (`TICK_WHEEL_OPT=1`).
- **UP → SMP 2-Core cost**: enabling `MINI_OS_SMP=1` with `MINI_OS_CPU_NUM=2` adds **`+3,132 B` Flash / `+1,016 B` Static RAM** in minimal core builds (or **`+4,496 B` Flash / `+1,304 B` Static RAM** in Full + MPU builds) for per-core scheduler structs (`g_cpu_sched[]`), IPI mailboxes, striped spinlocks, and SMP wake/migration logic.
- **2-Core → 4-Core scaling**: adding 2 more SMP cores (`2 → 4`) adds **`0 B` extra Flash** (`-68 B` code layout diff) and **`+1,784 B` Static RAM** (`~892 B` per additional core: `688 B` `g_cpu_sched[c]` + `172 B` `s_wq[c]` + IPI/sched-lock slots). Disabling hardware cache coherency (`MINI_OS_SMP_CACHE_COHERENT=0` on M7) adds **`+220 B` Flash / `0 B` RAM**.
- **Wave 1 + Wave 2 footprint delta**: static RAM rose primarily by **`+180 B` (`s_system_memory`)** from the 23-bin `O(1)` segregated allocator (`bin_bitmap` + `free_bins[23]`) plus Wave 1 object-safety hardening; Flash rose **`+704 B`..`+2,652 B`** across the bin allocator, SMP single-core fast paths, ranked mutex waitlists, and MPU/permission hardening.

### 9.2 Per-Module Object Breakdown (`text / data / bss`, Bytes)

| Module | `M7 UP Minimal` | `M7 UP Full + MPU` | `M7 SMP-2C Minimal` | `M7 SMP-4C Full (Coh)` |
| :--- | :--- | :--- | :--- | :--- |
| `schedule.c` | `3216 / 0 / 797` | `5178 / 0 / 853` | `6200 / 0 / 1873` | `8790 / 0 / 3389` |
| `thread.c` | `2610 / 0 / 16` | `5876 / 4 / 28` | `3228 / 0 / 24` | `6622 / 4 / 52` |
| `memory.c` | `1973 / 4 / 265` | `1973 / 4 / 265` | `2079 / 4 / 281` | `2079 / 4 / 281` |
| `mutex.c` | `1850 / 0 / 0` | `2376 / 4 / 8` | `1966 / 0 / 0` | `2498 / 4 / 8` |
| `queue.c` | `1156 / 0 / 0` | `1386 / 0 / 0` | `1232 / 0 / 0` | `1462 / 0 / 0` |
| `semaphore.c` | `876 / 0 / 0` | `1274 / 4 / 8` | `974 / 0 / 0` | `1368 / 4 / 8` |
| `port.c` + `port.S` | `1000 / 8 / 8` | `1296 / 12 / 12` | `1068 / 8 / 8` | `1372 / 12 / 24` |
| `timer.c` *(opt)* | `—` | `3377 / 8 / 1409` | `—` | `3385 / 8 / 1421` |
| `event.c` *(opt)* | `—` | `1616 / 0 / 0` | `—` | `1716 / 0 / 0` |
| `permission.c` *(opt)* | `—` | `2652 / 0 / 8` | `—` | `2864 / 0 / 8` |
| `topic.c` *(opt)* | `—` | `2460 / 0 / 0` | `—` | `2594 / 0 / 0` |
| `mbox.c` *(opt)* | `—` | `3596 / 0 / 0` | `—` | `3742 / 0 / 0` |
| `mpu.c` *(opt)* | `—` | `2554 / 4 / 29` | `—` | `2706 / 4 / 32` |
| `workqueue.c` *(opt)* | `—` | `1397 / 0 / 174` | `—` | `1561 / 0 / 690` |

### 9.3 Core Kernel Type Sizes (`sizeof`, Bytes)

| Type / Array | `M0/M7 UP Minimal` | `M7 UP Full + MPU` | `M7 SMP-2C Minimal` | `M7 SMP-4C Full + MPU` | Δ vs `5e9ee3c` (Full SMP-4C) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `mini_os_thread_t` (TCB) | `156` | `368` | `172` | `380` | `+12` (`last_core`, `wait_lock`, alignment) |
| `mini_os_cpu_sched_t` / `g_cpu_sched[]` | `652` / `652` | `688` / `688` | `652` / `1304` | `688` / `2752` | `0` (`-4 B` on Minimal UP) |
| `mini_os_memory_t` (pool / global heap) | `264` | `264` | `280` | `280` | `+180` (`free_bins[23]` + `bin_bitmap`) |
| `mini_os_event_t` | `—` | `96` | `—` | `96` | `+68` (`uint16_t bit_refs[32]` + `obj`) |
| `mini_os_mutex_t` | `64` | `100` | `64` | `100` | `+8` (`obj.magic` + embedded sem) |
| `mini_os_semaphore_t` | `48` | `64` | `48` | `64` | `+4` (`obj` growth under `PERMISSION=1`) |
| `mini_os_queue_t` | `60` | `72` | `60` | `72` | `+4` (`obj` growth under `PERMISSION=1`) |
| `mini_os_timer_t` | `—` | `84` | `—` | `84` | `+4` (`obj` growth under `PERMISSION=1`) |
| `mini_os_topic_t` / `mini_os_mbox_t` | `—` / `—` | `204` / `224` | `—` / `—` | `204` / `224` | `+12` / `+12` |
| `mini_os_obj_t` / `mini_os_smp_lock_t` | `2` / `8` | `12` / `8` | `2` / `16` | `12` / `16` | `+4` / `0` |

> *(Reference: full test suite ELFs including all test harnesses, UART `8 KB` `newlib` arena, and multi-hundred-KB stress contexts link to `109372 / 136 / 28308` on `test/qemu/build/mini_os_qemu` and `63976 / 120 / 892176` on `test/smp/build/app/mini_os_smp_renode`.)*

---

## 10. Standalone Build & Kernel Suites

`mini-os` builds standalone as `libmini-os.a` (default `-mcpu=cortex-m3`, overridable via `-DMINI_OS_MCU=...`, GCC/Clang + Ninja):

```sh
cd lib/mini-os
cmake --preset Debug
cmake --build --preset Debug

./test/qemu/run.sh   # Single-core Cortex-M7 kernel suite (11 phases, 236 checks)
./test/smp/run.sh    # 4-core Cortex-M7 Renode SMP suite (12 cases, 45 checks)
```

Without a parent `.config`, optional modules (`event.c`, `timer.c`, `permission.c`, `topic.c`, `mbox.c`, `mpu.c`, `workqueue.c`) compile into the archive and header switches fall back to `inc/mini_config.h` defaults. See [`test/README.md`](../test/README.md) for test suite details.

---

## Related Documents

- [memory_benchmark.md](memory_benchmark.md) — memory allocator fragmentation, throughput, and Cortex-M `.bss` footprint benchmarks
- [memory_footprint.md](../../../docs/en/memory_footprint.md) — four-backend memory benchmark (§4)
- [backend_switching.md](../../../docs/en/backend_switching.md) — OS backend switching and semantic differences
- [fast_path.md](../../../docs/en/fast_path.md) — `HARD` timer and ISR callback constraints
- [patterns.md](../../../docs/en/patterns.md) — `mini_tree` execution patterns
- [`README.md`](../README.md) — quick overview and three-tier configuration summary
