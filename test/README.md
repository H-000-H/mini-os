# mini-os Kernel Tests

Standalone kernel test suites with **zero dependency on `mini-tree` or vendor HALs**, split into two targets:

1. **Single-core QEMU Kernel Suite ([`test/qemu/`](qemu/))**: runs on `mps2-an500` (ARM Cortex-M7) across **11 phases (`00`..`10`), 236 assertions**.
2. **4-core Renode SMP Suite ([`test/smp/`](smp/))**: runs on Renode `nxp-s32k388` (4 x Cortex-M7) across **12 multi-core cases, 45 checks**, exercising cross-core IPIs, lock-free per-core workqueues, spinlocks, transitive PI chains and immediate remote-core IPI preemption, ACL permission whitelists/tamper recovery, SMP load balancing/affinity migration, `SCHED_DEADLINE`, and teardown/leak safety.

---

## 1. Single-Core QEMU Suite (`test/qemu/`)

```sh
cd test/qemu
./run.sh                # run all 11 phases
./run.sh 08 10          # select phases by number (compile-time TEST_PHASES filter)
./run.sh --list         # list available phases
```

Output streams line by line, ending with `RESULT: 236 pass, 0 fail` (non-zero exit code on failure).

| File / Phase | Coverage |
| :--- | :--- |
| `board.c`, `main.c`, `tst.h`, `mps2_an500.ld` | Vector table (`.mini_os_syscalls`, SVC, MemManage), CMSDK UART console, semihosting exit, phase runner |
| `t00_port_and_memory.c` (`[00]`) | CPUID probe, MSP sentinel, `svc_handler` callback, FPU context save/restore, I/D-cache maintenance (`r4-r11` preserved), spinlocks, heap/pool/aligned allocation |
| `t01_thread_and_sched.c` (`[01]`) | Thread lifecycle, 32-level bitmap preemption, same-priority rotation, `yield`, `join`/`detach`, cleanup callbacks, `suspend`/`resume`, round-robin time slicing |
| `t02_time_and_deadline.c` (`[02]`) | 31-slot Mersenne prime sorted time wheel, drift-free relative/until delays, 32-bit tick wrap, `MINI_OS_LONG_TIME`, same-priority EDF, global `SCHED_DEADLINE` (CBS/GRUB/miss/bandwidth) |
| `t03_semaphore.c` (`[03]`) | Counting/binary semaphores, max-count clamp, name registry lookup, `give_isr` wakeup, `enable_kill` + `MINI_OS_ERR_DEAD` and static reuse isolation |
| `t04_mutex.c` (`[04]`) | Normal/recursive locks, chained PI/DI inheritance & rollback, temporary DL-class promotion, `kill_held`, static teardown rejection |
| `t05_queue.c` (`[05]`) | Fixed-size FIFO queues, full/empty boundaries, multi-writer/reader concurrency, `send_isr`, `enable_kill` |
| `t06_event.c` (`[06]`) | 32-bit bitmap events: OR / WHOLE matching, snapshot consumption, multi-waiter `registered_bits`, `auto_clear` toggle, `give`/`take` aliases, `set_isr`, `kill` |
| `t07_timer_and_stress.c` (`[07]`) | HARD / SOFT timers, sorted prime-slot early exit, phase scatter (`phased`), ISR congestion deferral (`DEFER`), Tickless wakeup coalescing (`COALESCE`), `nearest_expire` rebuild, automatic single-core Tickless low-power sleep (`mini_os_lp_*`), concurrency stress & zero heap leak |
| `t08_permission_and_ipc.c` (`[08]`) | Object whitelist layer (dynamic/static, READ/WRITE/RW, immediate `remove` waiter eviction, `seal`, TCB `thread_uid` anti-spoofing, ISR isolation), global verify hook, `topic` pub-sub & zero-copy `mbox` |
| `t09_mpu_isolation.c` (`[09]`) | ARMv7-M hardware MPU sandbox (Regions 0..7), transparent `.mini_os_syscalls` `SVC #0xFE` gate for unprivileged threads, user-pointer rejection, `MemManage` single-thread termination & auto `mbox` recovery |
| `t10_ipi_and_workqueue.c` (`[10]`) | SMP IPI coalesced bitmap & lock-free payload mailbox, per-core lock-free MPSC workqueue (FIFO + `CLZ` priority + `RERUN` coalescing), SMP FPU init, per-core MPU & MSP sentinel checks |

---

## 2. Renode 4-Core SMP Suite (`test/smp/`)

Targets Renode `nxp-s32k388` (4 x ARM Cortex-M7 @ 320 MHz + MSCM directed IRQ IPIs) using a modular C++ layout (`board/`, `common/`, `cases/`, `app/`):

```sh
PATH="$HOME/tools/renode:$PATH" ./test/smp/run.sh                    # run all 12 SMP cases
PATH="$HOME/tools/renode:$PATH" ./test/smp/run.sh --list             # list available case_* names
PATH="$HOME/tools/renode:$PATH" ./test/smp/run.sh --case case_mutex_pi_chain_smp
```

| Source File | Covered Cases (`case_*`) & Focus |
| :--- | :--- |
| `case-bringup-and-ipi.cc` | `case_smp_bringup`, `case_ipi_cross_core`, `case_workqueue_cross_core` (4-core MC_ME bringup, MSCM IDs & payload IPI ring, 4-core lock-free MPSC workqueues) |
| `case-basic-contention.cc` | `case_spinlock_basic`, `case_mutex_basic_race` (4-core hierarchical spinlock contention, normal & recursive mutex stress) |
| `case-heavy-lock-storm.cc` | `case_thread_storm_locks`, `case_mutex_pi_chain_smp` (32-thread 4-core lock/heap/FPU storm, cross-core transitive `M2->M1` PI & timeout restore, **sub-tick immediate remote-core IPI preemption of `READY` mutex holders**) |
| `case-ipc-race.cc` | `case_sem_queue_event_storm`, `case_mbox_topic_perm_storm` (24-thread queue/sem/event storm, 16-thread topic/mbox + ACL + FNV-1a verification + tamper detection & dynamic revocation) |
| `case-sched-migrate-dl.cc` | `case_sched_migrate_dl` (20-thread idle-pull stealing, live affinity migration with FPU integrity, per-core `SCHED_DEADLINE` admission, and uniform SMP timeslice round-robin) |
| `case-teardown-and-memory.cc` | `case_memory_heap_timer_storm`, `case_teardown_kill_race` (24-thread 4 private pools + global heap + 16 HARD/SOFT timers, cross-core `enable_kill`, suspend/delete force-unlock & zero heap leak) |

---

## Three Prerequisites

1. **Preserve `.init_array`**: the kernel relies on constructors to initialize the heap, idle threads, and object registries; omitting them leaves a zero-byte heap.
2. **Keep newlib `_sbrk` separate from the kernel heap**: sharing `.bss` tail space allows `printf` internal allocations to corrupt kernel heap metadata; the QEMU suite reserves a dedicated `_sbrk` arena.
3. **Wire exception vectors directly to assembly handlers (`pendsv_handler`, `svc_handler`, `memmanage_handler`)**: wrapping them in C functions corrupts `LR` (`EXC_RETURN`) and stacked frame offsets. When `MINI_OS_MPU` is enabled, provide `.mini_os_syscalls` linker bounds and power-of-2 stack size/alignment (`>= 32 B`) for unprivileged threads.

## Known Limitations

- **QEMU TCG does not model physical L1 cache arrays or coherency**: `CLIDR`/`CCSIDR` read as `0` and cache maintenance registers behave as RAZ/WI no-ops. QEMU verifies control flow, parameter validation, and AAPCS `r4-r11`/`lr` preservation across all 6 cache APIs, while **DMA dirty-line writeback and non-coherent SMP D-cache invalidation** must still be validated on real silicon.
- Standard static thread TCBs and stacks require **8-byte alignment**; unprivileged threads under `MINI_OS_MPU` require power-of-2 stack size and base alignment (`>= 32 B`).
