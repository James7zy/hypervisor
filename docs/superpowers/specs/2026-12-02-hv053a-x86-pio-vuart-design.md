# HV-053 片 A：x86 端口 I/O 总线与 16550 vUART —— 设计

> 日期：2026-12-02。Linear [H-255](https://linear.app/jamestam/issue/H-255)（HV-053，批次 AMD-Core）。
> 前置：HV-052（IOIO 拦截全开、退出回 `sched_loop`）。时间盒：片 A ≤ 1 天，片 B ≤ 1.5 天。风险等级 **R2**
> （guest 可控的设备仿真入口，不改二级页表）。

## 切片（架构师裁定，记入 H-255）

H-255 一票两件事，大小差一个量级：端口 I/O 不需要解码器（IOIO 退出的 `EXITINFO1` 直接给出端口、宽度、方向，
`EXITINFO2` 给出下一条指令的 RIP），MMIO 则要移植 ACRN `instr_emul`（约 2500 行）。拆成：

- **片 A（本 spec）**：PIO 总线、SVM IOIO 退出、16550 vUART（0x3F8）接入现有控制台多路复用、x86 上的控制台输入。
- **片 B**：移植 ACRN 解码器、NPF → MMIO 总线、`vcpu_arch_io_complete`、MMIO 测试设备与解码器 host-test。

两片都合入后 H-255 才关。

## 范围决定（片 A）

1. **PIO 总线复用 MMIO 总线的区域表**（XL-012 的每 VM 总线）：`struct vm` 加一条 `struct mmio_bus pio`，`mmio.c` 的查找 /
   分发改为以总线为参数，`pio_bus_register / pio_bus_dispatch` 与 MMIO 版同形；访问描述沿用 `struct mmio_access`（`addr`
   即端口号）。不另起类型。放在通用层（`common/io/mmio.c`），不在 ADR-0032 第 5 条所列的 `arch/x86/common`：注册者
   `dm/vuart.c` 是通用代码，与 ACRN `register_pio_emulation_handler(vm, …)` 同形；ARM 构建也带这条空总线。生命周期同
   MMIO 总线：启动时每个槽位注册一次，destroy / create 不清空。记入 ADR-0006 HV-053 修订、ADR-0032 第 5 条注、钩子契约表
   `vm_arch_devices_init` 一行、`architecture-x86.md` §7。
2. **没人认领的端口按空 ISA 总线处理**：读得全 1，写丢弃，不停 vCPU；处理函数失败同样处理（目前没有会失败的 PIO 处理函数）。
   Linux 启动时会探测很多端口（PIC、PIT、CMOS……），停 vCPU 会让 HV-054 的 Linux 起不来。先例：ACRN `hv_emulate_pio`
   对 Service VM 与预启动 VM 用 `pio_default_read / write`（全 1 / 丢弃），只把后启动 VM 的端口转发给 DM。与 arm64 不同
   （那里没人认领的 MMIO 交给 Service VM 或停 vCPU）。`ponytail:` 注记，触发条件是 AMD-DM 接入 PIO 时**加上**后启动 VM
   的转发。
3. **串操作与 REP 先拒绝**：`INS / OUTS`（`EXITINFO1.STR`）或带 REP 的访问打印一行后停该 vCPU（票面“先拒绝并记录”）。
   这一行是自己的格式，不用 `park()` 的 `SVM exit 0x…`：
   `[hv] SVM IOIO: VM<n> port 0x<p> info=0x<i> rip=0x<r>: string / REP I/O refused, vCPU parked`。
4. **16550 与 PL011 共用后端**：`dm/vuart.c` 的 RX 环、按行缓冲与 `[vmN]` 前缀、焦点、复位不动；寄存器模型按板子选
   （`CONFIG_VUART_NS16550`，qemu_pc 的 defconfig 打开）：PL011 挂 MMIO 总线，16550 挂 PIO 总线（8 个端口）。16550 模型：
   RBR / THR、IER（只留低 4 位，Linux 的 UUE 探测依赖它）、IIR / FCR、LCR（DLAB 切换到 DLL / DLM）、MCR、LSR（THRE |
   TEMT 恒置，DR 随 RX 环）、MSR（恒为 0xB0：DCD | DSR | CTS）、SCR。IIR 优先级：收到数据 > THR 空 > 无，FIFO 打开
   （FCR 位 0）时高两位为 0xC0；不建模线路状态与 MSR 中断。任何宽度的访问都按该偏移的一个字节处理。不建模回环：Linux
   对传统 COM 口跳过回环探测（`UPF_SKIP_TEST`，凭记忆，未对照源码）。`vuart_reset` 也清 16550 寄存器。
   RX 中断使能 = `IER.ERBFI`；x86 还没有虚拟中断投递（HV-042/AMD），guest 只能轮询 LSR。
5. **x86 的控制台输入**：x86 还没有 IOAPIC 路由，物理 COM1 的 RX 中断进不来。pCPU0 的时间片 tick 顺带调用
   `console_rx_drain()`（与 arm64 的 RX 中断调用同一函数）。主机只在 `vcpu_arch_run` 的 `sti; nop; cli` 与空闲窗口开中断，
   那里不持锁，与 arm64 的 PL011 中断路径同一契约。（第三个开中断窗口是启动时 `vm_init` 之前的
   `lapic_timer_selftest`：那时收到的字节进 `vuarts[0]`，被 `vm_create` 的 `vuart_reset` 清掉，IER 为 0 不打中断，无害。）`ponytail:` 注记：pCPU0 没有 vCPU 可跑时输入（含 Ctrl-T 与 shell）
   要等（tick 只在进 guest 前武装）；真机上 16 字节 FIFO 每 10 ms 取一次，粘贴（115200 波特）会丢字节。触发条件是
   HV-042/AMD 把 IRQ 4 经 IOAPIC 路由进来（估约 25–30 行：重定向表项、IDT 门与入口桩、`x86_irq` 分支）。

## 设计

```mermaid
sequenceDiagram
    participant G as guest（VM0）
    participant S as svm.c
    participant B as common/io/mmio.c（PIO 总线）
    participant U as dm/vuart.c（16550 前端 + 共用后端）
    G->>S: OUT 0x3F8, AL → #VMEXIT(IOIO)
    S->>S: EXITINFO1 → 端口 / 宽度 / 方向；STR 或 REP → 拒绝、停 vCPU
    S->>B: pio_bus_dispatch(vm, acc)
    B->>U: ns16550 处理函数
    U->>U: THR → vuart_tx：焦点 VM 直出，其他 VM 攒行加 [vmN]
    S->>S: RIP = EXITINFO2
    Note over S: 读：AL / AX 合并进 RAX，EAX 零扩展；没人认领的端口读全 1
```

```mermaid
flowchart LR
    SVM["arch/x86/svm/svm.c<br/>IOIO 退出"] -->|pio_bus_dispatch| BUS["common/io/mmio.c<br/>mmio / pio 两条总线"]
    BUS --> V16["dm/vuart.c<br/>16550 前端"]
    BUS --> VPL["dm/vuart.c<br/>PL011 前端（arm64）"]
    V16 --> BE["vuart 后端：RX 环、按行 TX、焦点"]
    VPL --> BE
    TICK["arch/x86/common/lapic.c<br/>pCPU0 tick"] -->|console_rx_drain| CON["dm/console.c"]
    CON -->|vuart_rx| BE
```

- `EXITINFO1`：第 0 位 TYPE（1 = IN），第 2 位 STR，第 3 位 REP，第 4–6 位 SZ8 / SZ16 / SZ32，第 16–31 位端口。
- IN 的写回：1、2 字节只替换 AL / AX；4 字节写 EAX 并**无条件**清高 32 位（64 位模式的架构语义；传统 / 兼容模式下高
  32 位不可见，清零合法）。与 ACRN `emulate_pio_complete` 有意不同（它保留 63:32，64 位模式下不对）。片 B / AMD-DM 的
  `vcpu_arch_io_complete` 的 PIO 路径复用同一合并逻辑。RAX 在 VMCB 里。
- RIP = `EXITINFO2`：RFLAGS.TF 时会丢一次单步 #DB，现有 `skip()` 也一样；记下，不修。
- 统计：IOIO 退出计入 `VCPU_EXIT_DABT`（arm64 的 MMIO 中止也计在这里，`vm_list` 的“I/O”栏）。

## 设计模式检查（GoF）

- **Adapter**（两个，编译期选）：一个 vUART 后端（RX 环、按行 TX、焦点、复位），两个寄存器协议适配到它（PL011、16550），
  按 `CONFIG_VUART_NS16550` 选；不做运行期函数指针表（ADR-0032 第 5 条；每个板子只有一种 UART）。不叫 Bridge：没有
  独立选择的实现层级。
- 复用：XL-012 的每 VM 总线区域表与分发（总线参数化，不复制）、`console_rx_drain`、`vuart_rx / vuart_tx`。
- 放弃：PIO 专用的访问类型与总线类型（与 MMIO 完全同形）；整体移植 ACRN `dm/vuart.c`（916 行，自带 FIFO，耦合
  vPIC / vIOAPIC），只借它的寄存器语义。

## 测试

- **host-test**：`vuart_test` 再编一份 `-DCONFIG_VUART_NS16550`（`vuart16550_test`），测 16550 前端：DLAB 切换、LSR 的 DR / THRE、IER、
  IIR、SCR 读回、FCR 清 RX、TX 进后端；PIO 总线的注册 / 分发与 MMIO 总线互不干扰（`mmio` 的 host-test）。
- **场景 `uart`**（`make test-x86` 第四次 QEMU 运行，VM0 装 `uart0`、VM1 装 `uart1`；runner 的 `X86_TEST_INPUT` 从
  第 1 秒起每秒向串口送一次，早于 hypervisor 的 UART 初始化的字节会被它的 FCR 清掉，后面的副本补上）：
  - VM0 先 `HLT` 让给排队的 VM1（两个 vCPU0 都在 pCPU0），VM1 的行与拒绝行先出完，不会插进 VM0 的行；
  - 各自经 0x3F8 打印一行；VM0 是焦点，原样输出，VM1 的行带 `[vm1] ` 前缀；
  - 端口数据通路：SCR 写入再读回；没人认领的端口（COM2 0x2F8）`inb` 得 0xFF 且 RAX 其余字节不变，`inl` 得
    0xFFFFFFFF 且高 32 位清 0；
  - VM0 有界轮询 LSR.DR，收到 runner 送进来的字节后回显一行，`HC_GUEST_DONE(失败位)`；
  - VM1 最后执行 `outsb`：被拒绝并停 vCPU。
  - 期望：`[vm1] uart1 hi`；`uart0 hi`；`uart0 got x`；`done VM0 (x1=0x0)`；串操作拒绝行；禁止 `SVM exit 0x`（别的
    停机）、`[vm0]`（焦点不加前缀）、`(x1=0xf1)`（`outsb` 没被拒绝）。不禁止 `BUG`（见已知限制）。
  - 轮询上界 `POLLS` 远长于 10 s 超时，所以收不到输入表现为缺 `done VM0`，而不是 0x20 位。
- **变异**：不置 RIP = `EXITINFO2`（同一条 OUT 无限重复）；IN 不写回 RAX；`inl` 不清高位；没人认领的端口读 0 / 停 vCPU；
  串操作不拒绝；tick 不 drain（VM0 收不到输入）；16550 的 RBR 不从后端取 / LSR 不报 DR；DLAB 被忽略；SCR 不存；
  不在焦点的 VM 不加前缀。14 个全部被 `uart.txt` 抓到（2026-12-02）。

## 已知限制

- 没有虚拟中断：16550 的 RX / THRE 中断不投递，guest 只能轮询（HV-042/AMD）。THRE 按 IER.ETBEI 电平报告，不是 16550
  的“写 THR 或 ETBEI 0→1 置位、读 IIR 清除”一次性语义（ACRN `thre_int_pending`）；HV-042/AMD 投递该中断时改。
- 控制台输入只在 pCPU0 有 vCPU 在跑时轮询（范围决定 5）。
- 没人认领的端口不转发给 DM（范围决定 2）；串操作与 REP 不支持（范围决定 3）。
- 16550 的 FIFO 级别、调制解调器回环、波特率不建模（存而不用）。
- x86 每次启动打印 `[hv] BUG: vuart: VMn line 4 not claimable`：这一行早于本片，原因是 x86 的
  `vm_arch_virq_route` 在 HV-042/AMD 之前一律返回 NULL，`virq_claim` 因此拒绝。本片不修（范围锁），由 HV-042/AMD 消掉。

## 验收（片 A）

- `make test-x86` 四次运行全绿（含 `uart.txt`）；host-test 绿；`make test`（ARM）、`check-arch-boundary`、`test-x86-stub` 不变绿。
- `make test-linux`（关卡②固定项）：本片改了 ARM 的 Linux 控制台路径（`vuart_rx` 经前端判断是否打中断）、`mmio.c` 的分发
  与 `struct vm` 的布局。

## 关卡① 评审（2026-12-02，独立评审，approve with changes）

4 major / 7 minor / 3 nit，全部处理：

1. spec 写 `BOARD_VUART_NS16550`，过不了 `check-arch-boundary` → 改为 `CONFIG_VUART_NS16550`，`hypervisor/Kconfig` 补条目。
2. PIO 总线的位置与 ADR-0032 第 5 条、契约表、`architecture-x86.md` 冲突却没说 → 范围决定 1 写明理由，ADR-0006 修订、
   ADR-0032 注、契约表与 §7 同步。
3. 验收漏了 `make test-linux` → 补上。
4. H-255 没有记录切片与决定 → Linear 评论。
5. 测试计划自相矛盾（`park()` 会打印 `SVM exit 0x7b`）、`[vm1] got` 永远不会失败、guest 名字 → 拒绝行写成自己的格式，
   删掉空检查，同步名字。
6. 输入可能早于 UART 初始化被清掉 → 每秒重送。
7. VM0 第一个时间片在 `uart0 hi` 中间结束时 VM1 的行会插进去 → VM0 先 `HLT`。
8. 处理函数失败的语义、ACRN 先例、触发条件 → 范围决定 2。
9. 轮询注记不全（shell、真机溢出、触发条件不一致）→ 范围决定 5 与代码注释。
10. x86 启动的 `BUG: vuart` 行 → 已知限制，不修。
11. 16550 模型细节（THRE、IIR、MSR、回环、宽度、复位）→ 范围决定 4、代码注释与已知限制。
12. GoF 名称 → Adapter；记下放弃整体移植 ACRN `dm/vuart.c`。
13. IN 零扩展无条件、与 ACRN 的差异 → 设计一节。
14. 单步 #DB → 设计一节，不修。

## 关卡② 评审（2026-12-02，独立评审，approve with changes）

0 major / 2 minor / 4 nit，全部处理：

1. runner 的输入循环在父进程忽略 SIGPIPE 时永不结束 → `while printf …; do sleep 1; done 2>/dev/null`，第一次写失败即退出。
2. `vuart16550_test` 有一条空断言（DLM 写 0），且漏了 DLM 存取、IER 掩码、ERBFI 关时 IIR、MCR、复位清 LCR / FCR →
   补断言（DLM 写 0x05 读回、IER 写 0xFF 得 0x0F、IER=0x02 时 IIR=0xC2、MCR 读回 0x1F、复位后 LCR / MCR / IIR / RBR）。
3. `vuart.c` 注释仍写 Bridge → 改为 Adapter。
4. `svm.c` 写回注释有歧义 → “a 4-byte IN zero-extends into RAX”。
5. `mmio.c` / `mmio.h` 的“失败即停”只对 MMIO 总线成立 → 注明 PIO 读全 1。
6. 场景抓不到“打印了拒绝行却没停 vCPU”（会循环重复打印）；`lapic_timer_selftest` 是第三个开中断窗口 → 接受前者（与
   NPF 同一个 `VCPU_EV_OFF`），后者写进范围决定 5。
