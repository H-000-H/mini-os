# mini-os kernel tests

内核测试集，**不依赖 mini-tree 与厂商 HAL**，拆分为单核 QEMU 内核套件与 4 核 Renode SMP 多核套件两部分：

1. **单核 QEMU 内核套件（[`test/qemu/`](qemu/)）**：运行在 `mps2-an500`（ARM Cortex-M7），共 **11 个阶段（`00`..`10`）、221 项断言**。
2. **4 核 SMP 多核套件（[`test/smp/`](smp/)）**：运行在 Renode `nxp-s32k388`（4 × Cortex-M7），共 **12 个多核用例、45 项检查**，验证跨核 IPI、无锁工作队列、自旋锁、跨核 PI 链路与即时抢占、权限白名单/防篡改、负载均衡迁移、`SCHED_DEADLINE` 与硬件级内存安全回收。

---

## 1. QEMU 单核内核套件 (`test/qemu/`)

```sh
cd test/qemu
./run.sh                # 运行全部 11 个阶段
./run.sh 08 10          # 按阶段编号筛选运行（编译期注入 TEST_PHASES）
./run.sh --list         # 列出阶段编号
```

输出为流式打印，末行给出 `RESULT: 221 pass, 0 fail`；有失败时返回非 0。

| 文件 / 阶段 | 测试范围 |
| :--- | :--- |
| `board.c` · `main.c` · `tst.h` · `mps2_an500.ld` | 向量表（含 `.mini_os_syscalls` 段、SVC、MemManage）、CMSDK UART 控制台、semihosting 退出、runner |
| `t00_port_and_memory.c` (`[00]`) | CPUID 探针、MSP 哨兵、`svc_handler` 回调、FPU 压栈保护、I/D-Cache 维护（含 `r4-r11` 保护）、自旋锁、堆/内存池/对齐分配 |
| `t01_thread_and_sched.c` (`[01]`) | 线程生命周期、32 级位图抢占、同级轮转、`yield`、`join`/`detach`、cleanup 回调、`suspend`/`resume`、时间片轮转 |
| `t02_time_and_deadline.c` (`[02]`) | 31 槽质数排序时间轮、相对/绝对无漂移延时、32-bit 回绕、`MINI_OS_LONG_TIME`、同级 EDF、全局 `SCHED_DEADLINE`（CBS/GRUB/miss/bandwidth） |
| `t03_semaphore.c` (`[03]`) | 计数/二值信号量、上限钳位、按名查找、`give_isr` 唤醒、`enable_kill` + `MINI_OS_ERR_DEAD` 与静态复用隔离 |
| `t04_mutex.c` (`[04]`) | 递归/非递归锁、链式 PI/DI 继承与 rollback、`DL` 级临时提权、`kill_held` 与静态销毁保护 |
| `t05_queue.c` (`[05]`) | 定长 FIFO 消息队列、满/空边界、多写者/多读者并发、`send_isr`、`enable_kill` |
| `t06_event.c` (`[06]`) | 32-bit 位图事件对象：OR / WHOLE 匹配、快照消费、多等待者 `registered_bits`、`auto_clear` 开关、`give/take` 别名、`set_isr`、`kill` |
| `t07_timer_and_stress.c` (`[07]`) | HARD / SOFT 定时器、质数槽排序提前退出、相位分散（`phased`/scatter）、ISR 拥堵延后（`DEFER`）、Tickless 唤醒合并（`COALESCE`）、`nearest_expire` 重建、并发压测与零泄漏 |
| `t08_permission_and_ipc.c` (`[08]`) | 对象白名单权限层（动态/静态、READ/WRITE/RW、`remove` 即时驱逐阻塞者、`seal`、TCB `thread_uid` 防复用、`ISR` 隔离）、全局 verify hook、`topic` 与零拷贝 `mbox` |
| `t09_mpu_isolation.c` (`[09]`) | ARMv7-M 硬件 MPU 沙箱（Region 0..7）、非特权线程透明 `.mini_os_syscalls` `SVC #0xFE` 网关、用户指针越界拒绝、`MemManage` 单线程故障击杀与 `mbox` 自动恢复 |
| `t10_ipi_and_workqueue.c` (`[10]`) | SMP IPI 位图合并与无锁载荷队列、每核 MPSC 无锁工作队列（FIFO + `CLZ` 优先级 + `RERUN` 合并）、FPU SMP 初始化、MPU/MSP 每核状态检查 |

---

## 2. Renode 4 核 SMP 多核套件 (`test/smp/`)

基于 Renode `nxp-s32k388`（4 × ARM Cortex-M7 @ 320 MHz + MSCM 核间中断），工程采用标准 C++ 测试结构（`board/` · `common/` · `cases/` · `app/`）：

```sh
PATH="$HOME/tools/renode:$PATH" ./test/smp/run.sh                    # 运行全部 12 个多核用例
PATH="$HOME/tools/renode:$PATH" ./test/smp/run.sh --list             # 列出可用 case_* 名称
PATH="$HOME/tools/renode:$PATH" ./test/smp/run.sh --case case_mutex_pi_chain_smp
```

| 测试源文件 | 覆盖用例 (`case_*`) 与验证重点 |
| :--- | :--- |
| `case-bringup-and-ipi.cc` | `case_smp_bringup` · `case_ipi_cross_core` · `case_workqueue_cross_core`（4 核 MC_ME 拉起、MSCM 核心 ID 与载荷 IPI 环、4 核每核无锁 MPSC 工作队列） |
| `case-basic-contention.cc` | `case_spinlock_basic` · `case_mutex_basic_race`（4 核自旋锁层级冲突、普通/递归互斥锁精确计数竞争） |
| `case-heavy-lock-storm.cc` | `case_thread_storm_locks` · `case_mutex_pi_chain_smp`（32 线程跨 4 核锁/堆/FPU 风暴、跨核链式 `M2->M1` PI 传播与超时恢复、**跨核 PI 立即经 IPI 抢占远端核 `READY` 持锁者**） |
| `case-ipc-race.cc` | `case_sem_queue_event_storm` · `case_mbox_topic_perm_storm`（24 线程队列/信号量/事件风暴、16 线程 topic/mbox + 白名单 + FNV-1a 校验 + 篡改检测与动态撤权） |
| `case-sched-migrate-dl.cc` | `case_sched_migrate_dl`（20 线程空闲窃取 pull、运行时亲和性乒乓迁移与 FPU 校验、per-core `SCHED_DEADLINE` 准入与 SMP 统一时间片轮转） |
| `case-teardown-and-memory.cc` | `case_memory_heap_timer_storm` · `case_teardown_kill_race`（24 线程 4 私有内存池+全局堆+16 HARD/SOFT 定时器风暴、跨核 `enable_kill` 与 suspend/delete 强制解锁零泄漏） |

---

## 三个必须知道的前提

1. **`.init_array` 必须保留**：内核靠构造函数建堆、建 idle 线程、建注册表，漏了只会得到"堆为 0"的内核。
2. **newlib 的 `_sbrk` 不能和内核堆共用**：两者都从 `.bss` 末尾生长，共用会踩坏内核堆；测试固件为 newlib 单独预留 `_sbrk` arena。
3. **异常向量须直接指向汇编入口 (`pendsv_handler` / `svc_handler` / `memmanage_handler`)**：外包 C 函数会破坏 `LR` 里的 `EXC_RETURN` 与帧偏移；另外使用 `MINI_OS_MPU` 时须定义 `.mini_os_syscalls` 段并确保非特权线程静态栈按 `size`（2 的幂 ≥ 32 B）对齐。

## 已知限制

- **QEMU TCG 不模拟物理 L1 Cache 数据阵列与一致性**：`CLIDR`/`CCSIDR` 读回 `0`，维护寄存器按 RAZ/WI 放行。QEMU 完整覆盖 6 个 Cache 维护接口执行流与 `r4-r11`/`lr` 寄存器保护，但 **DMA 脏行回写 / 非一致性 SMP D-Cache 失效** 仍须在真实硬件验证。
- 普通静态线程 TCB/栈须 **8 字节对齐**；开启 `MINI_OS_MPU` 创建非特权线程时，其 PSP 栈长度与基址按 2 的幂（≥ 32 B）硬件对齐。
