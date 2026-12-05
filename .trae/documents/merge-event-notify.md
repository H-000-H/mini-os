# 合并 event group 与 notify 为单一原语

## Context

`mini-os` 里有两个高度重合的 32 位位图同步原语：

- **event group**（`inc/event.h` + `src/event.c`，`MINI_OS_EVENT`）：状态标志字，OR/WHOLE 等待、`get`/`clear`、`auto-clear`。
- **notify**（`inc/notify.h` + `src/notify.c`，`MINI_OS_NOTIFY`）：事件位图，触发/注册两份位图、`take` 快照消费、bit0 优先级。

调研确认 notify 的语义是 event 的**子集**：

- event 的 auto-clear 是 `event &= ~mask`
- notify 的快照消费是 `triggered &= ~(triggered & mask)`，展开即 `triggered & ~mask` —— **完全等价**
- notify 唯一真正新增的是 `registered_bits` 缓存（无人等待时 `give` O(1) 短路）
- event 独有：WHOLE 等待、`get`、`clear`、`set_auto_clear(false)`

同时两者各占一个 TCB 字段（`wait_mask` / `notify_mask`，各 4B）、各一套配置开关与 Kconfig 条目，测试也分散在 10 个文件里。目标：**合并成一个位图事件对象**，保留位优先级与快照消费，吸收 event 的全部能力，删掉 notify 的独立实现。

已确认的边界：内核自身（`src/`、`arch/`）不调用这两个原语；mini-tree 的 `core/` backend shim 也不调用，只有 `Kconfig.mini_tree` 与 `.config` 里有开关。所有 `wait` 调用点都传非 NULL 的 out，且没有测试直读结构体字段。

**用户已定决策**：统一改名 `mini_os_event_*`（去掉 `_group`）；只保留 `MINI_OS_EVENT` 一个开关。

## 统一后的语义

- 一个对象、一个 TCB 字段（`wait_mask`）、一个开关（`MINI_OS_EVENT`）。
- **默认消费**：命中后 `*out = bits & mask` 并清掉这些位（等价于 notify 的快照消费）。
- `set_auto_clear(false)` 退化为**状态字**语义（不消费、可重复 wait）。
- **位优先级**由调用方对 `out` 用 `MINI_OS_CTZ` 扫描（bit0 最高），内核不排序。
- `registered_bits` 保留为缓存：park 前 `registered_bits |= mask`，返回后扫 `wait_list` 重建；`set`/`give` 用 `(bits & registered_bits) != 0` 做 O(1) 短路。WHOLE 模式下短路依然安全（满足 WHOLE 必然 `bits & mask == mask != 0` 且 `mask ⊆ registered`，短路只是必要条件，精确判定仍遍历 `wait_list` 读 `thread->wait_mask`）。

## 结构体与 TCB

`inc/event.h` 的 `struct mini_os_event_group` 改为：

```c
struct mini_os_event
{
    mini_os_uint32_t event;            /* 触发/状态位图（保留原字段名） */
    mini_os_uint32_t registered_bits;  /* parked taker mask 并集缓存 */
    mini_os_list_t   wait_list;
    mini_os_obj_t    obj;
    mini_os_uint8_t  type;             /* mini_os_event_type_t 的值 */
    mini_os_bool_t   is_auto_clear;
};
```

字段顺序保证 ARM32 下无内部 padding，`sizeof == 20`（与现在的 event group 相同）；`type` 用 `uint8_t` 存枚举值以省 4B。

`inc/thread.h`：删除 `#if MINI_OS_NOTIFY` 的 `notify_mask`（L87-89），保留 `wait_mask`。`src/schedule.c` 的 `mini_os_sync_wait_park` 继续写 `wait_mask`，无需改动。

## API

核心（`inc/event.h` + `src/event.c`）：

- `mini_os_event_create(bits, type)` / `mini_os_event_create_static(ev, bits, type)`
- `mini_os_event_delete(ev)` / `mini_os_event_delete_static(ev)`（补齐 static 对称，模板取自 `src/notify.c` 的 `delete_common`）
- `mini_os_event_enable_kill(ev)`
- `mini_os_event_set(ev, bits)` / `mini_os_event_set_isr(ev, bits)` / `mini_os_event_set_all(ev)`
- `mini_os_event_get(ev, &bits)` / `mini_os_event_clear(ev, bits)` / `mini_os_event_set_auto_clear(ev, bool)`
- `mini_os_event_wait(ev, mask, timeout, out_bits)` —— `out_bits` 改为必填（NULL 返回 `ERR_INVAL`，已确认所有调用点都传非 NULL）

内联别名（`MINI_OS_STATIC_INLINE`，不进 `.c`，零额外代码）：

- `give = set`、`give_isr = set_isr`、`give_all = set(0xFFFFFFFF)`
- `take = wait`、`take_all = wait(0xFFFFFFFF, …)`、`try_take = wait(…, 0, …)`
- 注释注明：别名面向 OR 语义对象；WHOLE 对象上 `give` 是整字替换

枚举 `mini_os_event_type_t` 与 `MINI_OS_EVENT_WHOLE_TYPE` / `MINI_OS_EVENT_OR_TYPE` 名字保持不变。

## `src/event.c` 实现要点

- `create` / `create_static`：初始化 `event`、`registered_bits = 0`、`type`、`is_auto_clear = TRUE`、`obj`。
- 新增 `mini_os_event_rebuild_registered()`（搬 `src/notify.c` 的 `rebuild_registered`，改读 `wait_mask`）。
- `mini_os_event_wake_satisfied()` 入口加 `if ((event & registered_bits) == 0u) return MINI_OS_FALSE;`。
- `wait()`：park 前在同一临界区内 `registered_bits |= mask`（park 继续传 `mask`）；返回前若曾 park，清 `wait_mask` 并重建 `registered_bits`；命中分支按统一消费语义处理。
- 删除路径抽 `mini_os_event_delete_common(ev, is_static)`，销毁前清 `registered_bits`。

## 文件改动

**删除**：`inc/notify.h`、`src/notify.c`

**mini-os 修改**：

- `CMakeLists.txt`：删除 `MINI_OS_BUILD_NOTIFY` 段
- `inc/mini_config.h`：删除 `MINI_OS_NOTIFY` 与 `MINI_OS_NOTIFY_ARRAY_ENTRIES`
- `inc/thread.h`：删除 `notify_mask`
- `test/qemu/CMakeLists.txt`：删除 `-DCONFIG_MINI_OS_NOTIFY=1` 与 `src/notify.c`
- `test/qemu/tst.h`：删除 `notify.h` include
- `test/qemu/main.c`、`test/qemu/run.sh`：phase 14 描述改为统一 event 位图测试
- 9 个测试文件机械改名（`mini_os_event_group_` → `mini_os_event_`，`mini_os_event_group_t` → `mini_os_event_t`）：`fixtures.c`、`fixtures.h`、`t00_basics.c`、`t01_functional.c`、`t02_boundary_tests.c`、`t06_lifecycle_tests.c`、`t08_isr_static_kill_tests.c`、`t10_extra_boundary_tests.c`、`t11_abuse_boundary_tests.c`、`t12_remaining_tests.c`
- `test/qemu/t14_notify_tests.c` 改写为针对 `mini_os_event_t`：`notify_mask` 断言改为 `wait_mask`；保留 `registered_bits` 断言；新增 WHOLE（整字替换、缺位超时、registered 短路仍唤醒）、`get`/`clear`、`set_auto_clear(false)` 后连续两次 wait 均成功、`delete_static` 对称、别名 `take_all`/`try_take`/`give_all` 断言

**mini-tree 同步**：

- `Kconfig.mini_tree`：删除 `MINI_OS_NOTIFY`（L476-491）与 `MINI_OS_NOTIFY_ARRAY_ENTRIES`（L493-503），刷新 `MINI_OS_EVENT` 的 help 文本
- `test/board/config/mini_os.config`、`net-mini_os.config`：删除 `CONFIG_MINI_OS_NOTIFY` 行
- `lib/mini-os` 副本：按上次方式逐文件同步（含文档）

**文档**：

- `README.md`：Features 表删除 Notify 行、开关表删除 `MINI_OS_NOTIFY`、CMake 说明去掉 `src/notify.c`
- `docs/mini-os.md`：§3.4 与 §3.5 合并为一节（统一原语 + 别名 + 与旧 notify 的对应关系），§7 配置表删除 `MINI_OS_NOTIFY` 行，§8.1/§8.4 更新
- `test/README.md`：更新 t14 描述与用例总数

## 验证

```sh
cd /home/h-000-h/projects/mcu/lib/mini-os
clang-format --dry-run --Werror inc/event.h src/event.c inc/thread.h test/qemu/*.c
arm-none-eabi-gcc -fsyntax-only -mcpu=cortex-m7 -mthumb -Iinc -DMINI_OS_EVENT=1 src/event.c
arm-none-eabi-gcc -fsyntax-only -mcpu=cortex-m7 -mthumb -Iinc -DMINI_OS_EVENT=0 src/event.c
cd test/qemu && ./run.sh 14 && ./run.sh          # 期望 0 fail
grep -rn "notify\|MINI_OS_NOTIFY\|event_group" /home/h-000-h/projects/mcu/lib/mini-os \
    /home/h-000-h/projects/mcu/lib/mini-tree/Kconfig.mini_tree   # 应无残留
```

mini-tree 副本同步后同样跑一次 `./run.sh 14`（需要绕过 sandbox 写入限制）。

## 风险

- **API 破坏性变更**：`mini_os_event_group_*` 全部改名，`MINI_OS_NOTIFY` 移除。mini-os 与 mini-tree 内部均无调用点，风险集中在测试改名（机械替换，需确认无遗漏）。
- `out_bits` 由可选改为必填：已确认全部调用点传非 NULL。
- `registered_bits` 只作缓存，漂移只会造成多余遍历，不影响正确性（精确判定始终遍历 `wait_list`）。
- WHOLE 对象上 `give` 别名是整字替换而非 OR，需在文档与注释中写明。
