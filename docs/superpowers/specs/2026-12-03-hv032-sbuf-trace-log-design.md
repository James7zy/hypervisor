# HV-032：共享缓冲区 sbuf 与 trace / log 接口（hypervisor 侧）

**状态**：实现完成，gate 全部通过（见“结果”），待关卡②（2026-12-03）。
**Linear**：H-183。**架构覆盖**：通用（`hypervisor/debug/sbuf.c`、`lib/print.c`、`hypercall.c`）；新增一对 arch 钩子，arm64 与 x86 都实现。
arm64 有 QEMU 场景；x86 编译并跑 `make test-x86`，没有 x86 专用场景（见“不做”）。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。

## 目标

hypervisor 侧的 ACRN 格式 sbuf 环形缓冲区，以及其上的 trace 事件接口和分级 log 接口：

- 每个 pCPU、每种类型（`ACRN_TRACE`、`ACRN_HVLOG`）一个缓冲区。槽大小固定；hypervisor 是唯一的生产者，Service VM 是唯一的消费者，无锁。
- 缓冲区由 Service VM 在自己的 RAM 里分配，经新 hypercall 按 pCPU、按类型登记 GPA。
- 只在 debug 构建里有，release 构建整个编译掉。
- Service VM 侧的收集器（HSM-011）不在本票；本票自带一个测试消费者。

## 现状（`git grep` 核实）

- **没有任何 trace 或 log 缓冲**：`git grep -n "sbuf\|trace_2l" hypervisor` 在 4766414 上没有结果，`hypervisor/debug/` 只有 `.gitkeep`。
  HV-022 只有每 vCPU 的计数器（`vcpu_stats.h`），EL2 shell 能看到，Service VM 看不到。
- **printk**（`lib/print.c`）：一把全局 `print_lock` 保护，逐字符直接写 UART，不分级，也不支持 `%lu`。
- **release 怎么关调试功能**（HV-030）：没有 `CONFIG_DEBUG_UART` 就是 release。`hypervisor/Makefile` 按这个开关决定编不编 `dm/console.o`、`dm/hv_shell.o`；
  `print.c` 在 release 下不写 UART。
- **EL2 看不到 guest RAM**（HV-038）：`cpu_arch_map_ram/unmap_ram` 是每个 pCPU 一个临时窗口（`L1[256+cpu]`，2 MB 块），一次只能开一个，用完立即
  unmap，并做广播的 `tlbi vae2is`。
- **Service VM 的 RAM 边界**：`HC_VM_MEM_REGION` 只认 `config->mem_base/mem_size` 里的 GPA，每页都用调用者自己的二级页表翻译（HV-039）；
  Service VM 的二级页表里另外还映射了 EL2 的 io_req 页和设备窗口，那些不归它支配。
- **EL2 的中断**：EL2 代码运行时一直屏蔽中断，只有调度器的空闲窗口（`idle_window`）例外（`spinlock.h` 头注释）；`spin_lock` 不屏蔽中断。
- **ACRN 参照**（`../acrn-hypervisor`）：
  - `acrn_common.h` 的 `struct shared_buf`：64 字节头，magic `0x5aa57aa71aa13aa3`，`SBUF_MAX_SIZE` 4 MB，flags `OVERRUN_CNT_EN`/`OVERWRITE_EN`；
  - `common/sbuf.c` 的 `sbuf_put`：每次都重新读 `ele_size`，也不检查 head / tail 的范围；
  - `debug/sbuf.c` 的 `sbuf_share_setup` 直接保存 HVA；`hcall_setup_sbuf` 的参数是 `{cpu_id, sbuf_id, gpa}`，不接受 GPA 0；
  - `debug/trace.c` 的 32 字节 `trace_entry` 和 `TRACE_2L`；
  - `debug/logmsg.c` 的 `do_logmsg`：每条消息先加 `"[<us>us][cpu=..][..][sev=..][seq=..]:"` 前缀，再按 80 字节（`LOG_ENTRY_SIZE`）切成若干条目；
  - 消费端是 DM 的 `core/sbuf.c` 和 `misc/debug_tools/acrn_log`（按 `"][seq="` 识别消息开头，读到含 NUL 的条目为止）。

## 决定

### 格式与 ABI（ABI 1.5，ADR-0035 规则 1）

- **布局**：`include/sbuf.h` 照抄 ACRN 的 `struct shared_buf`（`_Static_assert` 为 64 字节）、magic 和两个 flag。
  条目格式：trace 是 `struct trace_entry`（`include/trace.h`，32 字节：`tsc`、48 位 `id`、`n_data`、`cpu`、两个 u64），log 是 80 字节的文本。
  id 号沿用 ACRN 的：`TRACE_VM_EXIT` 0x10、`TRACE_VMEXIT_EXTERNAL_INTERRUPT` 0x10001、`TRACE_VMEXIT_VMCALL` 0x10012。
- **`HC_SETUP_SBUF`** = `HC_NR(HC_MOD_MEM, 2)` = `0x0302`（ACRN 也把它放在 MEM 组）。只限 Service VM。参数放在寄存器里，和本工程其他调用一样，不用 ACRN 的参数结构体：

| 参数 | 含义 |
|---|---|
| a1 | pCPU（< `NR_CPUS`，按 64 位比较） |
| a2 | 缓冲区 id：0 trace，1 log |
| a3 | 页对齐的 GPA，指向调用者已经初始化好的 `shared_buf`；0 表示注销 |

| 返回 | 条件 |
|---|---|
| `HC_OK`，值字 = 被替换那次登记的统计 | 成功。`[31:0]` 是没放进去的条目数，`HC_SBUF_STOPPED`（bit 32）表示因 head 或 tail 损坏而停下；以前没登记过就是 0 |
| `HC_EPERM` | 调用者不是 Service VM |
| `HC_EINVAL` | pCPU 或 id 越界；GPA 没对齐；缓冲区不全在调用者的 RAM 里，或者在 host PA 上不连续；头不合格（见下）。失败时什么都不变，旧的登记仍然有效 |
| `HC_ENOSYS` | release 构建：调用不在分发表里 |

- 与 ACRN 的区别：多了“GPA 0 = 注销”和返回统计字。Service VM 释放缓冲区之前必须先注销，否则 hypervisor 还会往那块内存里写。
- **Linux gate 不变**：HSM 报告的是 min(hypervisor minor, 自己的 3) = 1.3。

### 不可信的头

缓冲区在 Service VM 的内存里，消费者随时可能改写它。

- **登记时**：经 HV-038 窗口把头读一次，拷贝成快照。检查以下各项，全部通过才登记：
  - `magic`；
  - `ele_size` 等于该 id 的条目大小（32 或 80）；
  - `ele_num ≥ 2`；
  - `size == ele_num × ele_size`，用 64 位计算，防止回绕；
  - 头加环不超过 128 KB；
  - 初始的 head、tail 都小于 `size`，且是 `ele_size` 的整数倍；
  - 整个缓冲区都在调用者的配置 RAM 里，而且每一页翻译后在 host PA 上连续。

  hypervisor 自己保存 `ele_size` 和 `size`，以后再也不读头里的这两个字段。
- **每次 put**：head、tail、flags 各读一次，先检查后使用：head 和 tail 都要小于 hypervisor 保存的 `size`，且是 `ele_size` 的整数倍。
  这两个值是 guest 能控制的仅有的下标，所以写入的位置 `64 + tail` 一定落在环内。
  不合格就不写，把这个槽标成 stopped，之后每个事件都只计入丢弃数，直到 Service VM 重新登记。
- **溢出语义与 ACRN 相同**：满了而且没设 `OVERWRITE_EN`，就丢掉新条目；设了就覆盖最旧的条目并推进 head，再设 `OVERRUN_CNT_EN` 时 `overrun_cnt` 加一。
  hypervisor 另外有自己的计数（返回字的低 32 位），把满、忙、损坏三种丢弃都算进去，不依赖 guest 可写的字段。

### 映射：每个缓冲区一个长期槽（新钩子 `cpu_arch_map_ram_slot/unmap_ram_slot`）

HV-038 的窗口是一次性的：每个 pCPU 只有一个，用完立即 unmap，unmap 时广播 TLBI。
如果每次 trace 都借这个窗口，每次退出都要做一次广播 TLBI。在 TCG 上，这会让所有 vCPU 同步停下；在真机上，就是每次退出一条 DVM 消息。
而且某条路径正开着窗口时，事件只能丢掉。所以 trace 不借窗口，选长期映射：

- **arm64**：窗口后面的 `L1[256 + NR_CPUS]` 指向一张 L2 表，L2 再指向一张 L3 表。L3 表分成 16 个槽，每槽 128 KB（32 页）。
  `map_ram_slot(slot, pa, len)` 只映射缓冲区本身的 4 KB 页（Normal WB、RW、XN），不映射周围的 2 MB，所有 pCPU 都看得到。
  `unmap_ram_slot` 清掉整个槽，并逐页 `tlbi vae2is`。只在登记和注销时发生，不在热路径上。
  页表多了 8 KB 的 `.bss`；镜像末端离 2 MB 上限还有约 212 KB（`__stack_top` 0x401cb1c0）。
- **x86**：RAM 在 ring 0 恒等映射，直接返回 pa，沿用 `cpu_arch_map_ram` 已有的 shortcut。
- 槽号 = pCPU × 2 + id；`NR_CPUS × 2 ≤ 16` 由 `_Static_assert` 保证，RK3588 的 8 核正好用满。头的快照仍然经一次性窗口读取，因为那时还不知道缓冲区多长。

### 并发与重入

- **单生产者**：每个 pCPU 只写自己的两个槽（`slots[current_vcpu_id()]`），消费者只写 head。
  写完条目后先做 release fence，再写 tail（覆盖模式下 head 在 tail 之前写），与 ACRN 的 `cpu_write_memory_barrier` 对应。
- **每槽一个 try-lock（`busy`）**：
  - put 拿不到锁时不等，把这个事件计为丢弃后返回；
  - 登记和注销在另一个 pCPU 上自旋取锁，只会等到一次正在进行的 put 结束（几次 store）。

  这样 put 可以在任何上下文里调用：即使将来有中断打断同一 pCPU 上的 put，并且也去 trace，嵌套的那次也只会丢一个事件，不会死锁。
  **不靠关中断**。EL2 现在本来就屏蔽中断，但 try-lock 不依赖这个前提，也就不需要新的“屏蔽/恢复”钩子。
- **登记前不碰 per-CPU 状态**：全局计数 `registered`（现存登记数）为 0 时，`trace_2l` 和 printk 的 `sbuf_log_on` 立即返回，不调用 `current_vcpu_id()`。
  启动早期的 printk 发生在本 pCPU 的 percpu 绑定之前（x86 的 GS base 还是 0，读出来的 `cpu_id` 是垃圾，下标越界）；`test-x86` 第一次运行时就卡在这里，
  连 banner 都没有。登记只能来自已经在运行的 Service VM，那时所有 pCPU 都已绑定。触发条件：以后若允许 pCPU 在 VM 运行后才上线，
  就要改成按 pCPU 判断“已绑定”。
- **锁序**：`print_lock` → 槽锁。put 从不打印。登记时先在锁外读头并检查，再在锁内换映射，释放锁之后才 printk。所以没有反向的锁序。

### trace 与 log 接口

- **`trace_2l(evid, e, f)`**（`include/trace.h`，即 ACRN 的 `TRACE_2L`）：时间戳取 `cpu_arch_now()`（arm64 的 CNTPCT、x86 的 TSC）。
  `cpu` 是本 pCPU。没登记时只做一次 relaxed 读就返回。release 构建下是空的 `static inline`。
- **探针**，三处热路径，都是一行：
  - 通用的 `hypercall_dispatch` 入口：`TRACE_VMEXIT_VMCALL(vmid, 调用号)`，两种架构都覆盖，被拒绝的调用和未知调用也记录；
  - arm64 的 `handle_exit`：`TRACE_VM_EXIT(ESR, ELR)`，紧挨着 HV-022 的计数；
  - arm64 的 `el2_irq_handler` 入口：`TRACE_VMEXIT_EXTERNAL_INTERRUPT(intid)`。arm64 的 IRQ 退出不经过 `handle_exit`，没有这个探针就漏掉大部分退出；
    这个 id 在空闲窗口里收到的 IRQ 上也会记录；
  - x86 SVM 的退出分发：`TRACE_VM_EXIT(EXITCODE, RIP)`。
- **分级 log**：
  - `printk.h` 加了 ACRN 的四个级别 `LOG_ERROR 3`、`LOG_WARNING 4`、`LOG_INFO 5`、`LOG_DEBUG 6`（数字越小越严重），以及 `printk_level(level, fmt, ...)`；
    `printk` 本身就是 `LOG_INFO`；
  - 控制台照旧输出所有级别，现有的所有 expect 文件都不受影响；
  - 级别 ≤ `LOG_MEM_LEVEL`（`LOG_INFO`）、且本 pCPU 登记了 log 缓冲区时，`print.c` 在 `print_lock` 内把同一条消息另外格式化进一个 320 字节的行缓冲。
    行首加 ACRN 的 `"[<us>us][cpu=<n>][sev=<level>][seq=<n>]:"` 前缀（没有 ACRN 的线程名字段；`acrnlog` 只认 `"][seq="`），去掉结尾换行，
    再由 `sbuf_log_put` 按 80 字节切成条目。最后一个条目一定含 NUL：正好填满时多放一个空条目，这修了 ACRN 的边界情况。超过 320 字节的部分截掉。
    中途放不下时停在第一个失败的条目，与 ACRN 的 `sbuf_put_many` 相同；
  - 为了打印微秒时间戳，printk 加了 `%lu`。

### release 构建

`hypervisor/Makefile` 把 `debug/sbuf.o` 放进 HV-030 的同一个 `CONFIG_DEBUG_UART` 分支。`hypercall.c` 里的分发表条目和处理函数在 `#ifdef` 里，所以 release 下这个调用返回 `HC_ENOSYS`。
`trace.h` 的探针在 release 下是空的 inline，`print.c` 的行缓冲同样在 `#ifdef` 里。release 镜像里没有 `sbuf`、`trace_2l` 符号（`nm` 核实）。
arm64 的两个槽钩子和 8 KB 页表在 release 里保留，因为钩子是 arch 契约的一部分，没有调用者。

```mermaid
sequenceDiagram
    participant S as Service VM（消费者）
    participant H as hypercall.c / debug/sbuf.c
    participant A as arch（map_ram / map_ram_slot）
    participant P as 热路径（同一 pCPU 的退出、IRQ、hypercall、printk）
    S->>S: 在自己 RAM 里分配页对齐缓冲区，初始化 shared_buf 头
    S->>H: HC_SETUP_SBUF(pCPU, id, GPA)
    H->>H: 角色、pCPU / id、对齐、RAM 边界、PA 连续
    H->>A: map_ram（窗口）读头快照，unmap
    H->>H: magic / ele_size / ele_num / size / 128 KB / head、tail
    H->>H: 取槽锁（等一次进行中的 put）
    H->>A: unmap_ram_slot（旧的，若有）+ map_ram_slot（新的，4 KB 页）
    H-->>S: HC_OK，值字 = 旧登记的统计
    loop 每个事件
        P->>H: trace_2l / printk → put
        H->>H: try-lock，失败则丢弃计数
        H->>H: 读一次 head/tail，按自己的 size/ele_size 校验
        H->>H: 写条目 → release → (覆盖时 head) → tail
    end
    S->>S: 读 tail，从 head 取条目，推进 head
    S->>H: HC_SETUP_SBUF(pCPU, id, 0)：注销
    H-->>S: 丢弃数 | STOPPED
```

### GoF 对照

- **Proxy（保护代理）**：`cpu_arch_map_ram_slot` 和 HV-038 的窗口是同一个思路，调用者拿到的是一段受控的映射，而不是 PA 本身。
  它用已有的 `*_arch_*` 钩子形态表达，没有新的间接层。
- **Producer–Consumer 环**不是 GoF 模式。这里按 ACRN 的布局实现，没有另包一层对象。
- **Strategy / 函数指针表的 log sink**：放弃。只有两个去处，控制台和本 pCPU 的 log 缓冲区，`print.c` 里一个 `if` 就够；
  加 sink 表只是为了“以后可能”，ponytail 规则不允许。
- **Observer（订阅者链）**：放弃。理由同上。trace 的消费者是 Service VM，不在 hypervisor 里。
- **Singleton**：每 pCPU 的槽就是一张静态表，和 `percpu[]` 同一形态，不另包装。

## 不做

- **Service VM 侧收集器（HSM-011）**：HSM / DM 都不调用这个 hypercall，pinned initramfs 不变。
  触发条件：做 HSM-011 时，在 `hsm_hc.h` 加 `0x0302`，在 uapi 加 ioctl，把 HSM 的 minor 升到 5。卸载或关机前要注销。
- **Service VM 停机时自动注销（ACRN 的 `sbuf_reset`）**：Service VM 不能被复位或销毁（`teardown_check` 返回 EPERM），关机后它的 RAM 不会再分给别人。
  按 ABI，内核换代（kexec）或释放缓冲区之前注销是消费者的责任。触发条件：一旦允许 Service VM 重启，就在重启路径里注销全部登记。
- **运行时调整级别**（ACRN 的 shell 命令 `loglevel`）：`LOG_MEM_LEVEL` 是编译期常量，控制台不按级别过滤。
  `shortcut:` 触发条件：HSM-011 需要按级别收集，或者 shell 需要静音。
- **`TRACE_4I/6C/16STR`、函数进出 trace**：只做了 `TRACE_2L`，三个探针都用它。需要别的载荷格式时再加。
- **大于 128 KB 的缓冲区**（ACRN 上限 4 MB）：一张 L3 表放 16 个槽。`shortcut:` 触发条件：收集器需要更大的缓冲区时，每槽改用多张 L3 表或 2 MB 块。
- **x86 的 QEMU 场景**：通用代码和钩子在 x86 上编译，并跑 `make test-x86` 回归；没有 x86 的 Service VM 测试来消费缓冲区。
- **测试 guest 的缓存一致性**：SVM 测试 guest 关着 MMU，读到的是 Device 属性。真机上要先 `DC CIVAC` 才能看到 EL2 经可缓存映射写进去的内容。
  QEMU 不模拟缓存，所以场景能通过。真正的消费者（Linux）用 WB 映射，两边一致。

## 验证

- **host-test `sbuf_test`**：编译的是真实的 `debug/sbuf.c` 和 `lib/print.c`，按 debug 构建编译；guest RAM 用一个 host 数组。
  - put：顺序写入；满时什么都不写；回绕到 0；覆盖模式推进 head，`overrun_cnt` 只在设了 `CNT_EN` 时加；
    8 组损坏的 head/tail（越界、未对齐、接近 2³²，头里的 `size` 也被改大）都返回 −1，整块内存一字节不变。
  - 登记：
    - pCPU、id 越界，包括超过 32 位的值；未对齐的 GPA（即使那里有合格的头）；RAM 之外；跨过 RAM 末端；host PA 不连续；窗口正被占用；
    - 头的每一项检查；u32 乘法回绕；
    - 128 KB 正好可以；被拒绝时旧登记不变，包括超大的情况；
    - 槽号；替换时返回旧统计；注销。
  - trace：条目字段和 ACRN 的字节布局；别的 pCPU 不写这个缓冲区；
    put 中途被“中断”再 trace 一次（用测试自己的 `memcpy` 模拟），嵌套的那次丢弃并计数，不死锁，外层条目完整；
    满了计数；损坏后停下，即使修好也不再写，重新登记后恢复。
  - 早期：percpu 指针为 NULL 时 printk 和 `trace_2l` 不崩溃（开头一次；所有登记注销后再一次，检查计数回到 0）。
  - log：没登记时只上控制台；登记消息本身就是第一条；前缀格式；控制台上没有前缀；`LOG_DEBUG` 不进缓冲、`LOG_ERROR` 进；
    正好 2 个条目时多一个空条目；截断到 320 字节；环满时丢弃并计数；`%lu`。
- **host-test `hypercall_test`**（改为按 debug 构建编译，`sbuf_setup` 打桩）：号码 `0x0302`、`HC_SBUF_STOPPED`、版本 1.5、非 Service VM 返回 EPERM、
  64 位参数原样传下去、失败时值字不动；每个调用都产生一条 `TRACE_VMEXIT_VMCALL`（vmid、调用号）。
- **QEMU 场景 `test-qemu-sbuf`**（进 `make test`，svm_dual，两个 VM 用同一个二进制）：VM0 是 Service VM，跑在 pCPU0 上，在自己的 RAM 里放两页缓冲区，依次检查：
  - 7 种登记被拒（RAM 外、未对齐、pCPU、id、magic、ele_size、超过 128 KB）；
  - 登记 pCPU0 的 trace（64 条）。分 5 轮，每轮做 20 次 `HC_VERSION` 后读空环。每个条目的 cpu 是 0、id 已知、时间戳不倒退；
    VMCALL 条目正好 100 条（vmid 0、调用号 0），HVC 退出至少 100 条，环回绕过；
  - 覆盖模式：100 次调用不读，`overrun_cnt` 大于 0，head 被推进，环处于满状态；
  - 不覆盖：100 次调用不读，然后注销，返回字里的丢弃数至少 100，没有 STOPPED；
  - 重新登记后把 tail 改到环外，再做 5 次调用：tail、head 都不变，环后面的 canary 字节都不变，注销返回 STOPPED 且丢弃数至少 5；
  - 登记 pCPU0 的 log：第一条就是登记消息，格式是 ACRN 的；
  - VM1 调用返回 −2。
- **变异**：每个新检查一次，跑完恢复；结果见“结果”。

## 结果

2026-12-03，最终代码（含 `registered` 守卫），工具链 arm-gnu 13.3.rel1。

| gate | 结果 |
|---|---|
| `make host-test` | rc=0；`sbuf_test` 117 条断言、`hypercall_test` 265 条断言 PASS |
| `make test` | rc=0；4 项静态检查 + 39 个 QEMU 场景，`test-qemu-sbuf` ALL PASS。日志里唯一的 FAIL 行是 pause-fault 有意的负向 oracle |
| `make test-linux` | rc=0，`Linux XVM PASS`。因为共享镜像已换代，用的是本分支 `tests/linux-gate.sha256` 钉住的备份镜像（`linux-6.12.103.pre-pci` 的 Image、`/tmp/initramfs-pre-dm012.cpio.gz`），sha 校验通过 |
| `make test-x86` | rc=0，9 个 expect 全部 PASS。第一次运行 rc=2：printk 在 percpu 绑定前读 `current_vcpu_id()`（见“并发与重入”），加了 `registered` 守卫后通过 |
| `make check-arch-boundary` | PASS（`make test` 里也跑） |
| release 冒烟 | `build/rel-linux`（`qemu_virt_release_defconfig`、`HV_GUEST=linux`）构建 rc=0；`nm` 里没有 `sbuf*`、`trace_2l`、`log_line`，只剩空操作的 `printk_level`，以及槽钩子和 `slot_l2/slot_l3`；Linux 启动到 `vm0:~ #`，输出里 0 行 `[hv]`。这次冒烟在加 `registered` 守卫之前跑；守卫只在 `debug/sbuf.c` 里，release 不编译这个文件 |
| feat 提交单独 | `git archive` 导出后 `make host-test` rc=0，arm64 构建 rc=0 |

镜像：`__stack_top` 0x401cb1c0（基线 4766414 是 0x401c81c0，多了约 12 KB），离 0x40200000 上限还有约 212 KB。

**变异**（每次一处，跑完恢复，`git diff` 确认还原）：host 上 31 个，全部被杀：

- put：head、tail 越界；head、tail 未对齐；满时不设覆盖也写；不设 `CNT_EN` 也计 overrun；覆盖时不推进 head；损坏后不停；忙时不计数；
  嵌套 put 改成自旋等锁（超时，即死锁）；
- 登记：magic、ele_size、ele_num ≥ 2、size 一致、128 KB 上限、初始 head/tail、只检查头那一页、PA 连续、RAM 边界、GPA 对齐、pCPU 截成 32 位、
  窗口忙时照用，每项去掉一个；
- log：去掉级别过滤；保留结尾换行；没有空的结束条目；前缀也上控制台；
- 分发：角色改成 ANY；去掉 hypercall 探针；
- 守卫：去掉 `trace_2l` 的、去掉 `sbuf_log_on` 的、注销时不减计数。

另外，sbuf.c 里 4 个最初没有被杀的变异（嵌套自旋、128 KB、GPA 对齐、窗口忙），补了测试后都被杀。
QEMU 变异 1 个：去掉 put 里的 `tail >= size` 检查，`test-qemu-sbuf` rc=2（`corrupt tail stopped the producer` 未出现，VM0 没有报 done）。

**flake**：本次没有遇到需要单独重跑的时间敏感失败。

**超时**：在 1 天的时间盒内完成。
