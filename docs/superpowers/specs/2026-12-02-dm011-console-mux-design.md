# DM-011：vUART 与控制台多路复用 —— 设计

> 2026-12-02。关卡①评审 approve with changes（1 blocker、3 major、4 minor），已并入下文“关卡①修订”。Linear [H-157](https://linear.app/jamestam/issue/H-157)（批次 DM-Core 设备部分）。并入 [H-249](https://linear.app/jamestam/issue/H-249)
> （焦点停在不消费输入的 VM 上时控制台卡死）：票面“收发缓冲与中断语义”就是它的问题，分开做会两次改同一段代码。

## 现状

- 每个 VM 一个 PL011 vUART（`hypervisor/dm/vuart.c`），焦点切换（`vm_console N`、Ctrl-T 进出 EL2 shell）已有。
- **输入**：`console_rx_drain` 在焦点 VM 的 256 字节环满时**停止读物理 FIFO**（为了不丢字节）。焦点在不读输入的 VM（EMPTY 的 VM2、
  关机的 VM1、不读 UART 的 SVM 用例）上时，环满后 Ctrl-T 永远读不到——控制台与 EL2 shell 一起卡死（H-249）；环在 create 时不清空。
- **输出**：每个 VM 的 DR 写直接 `console_putc`，所有 VM 的字节在物理 UART 上**逐字节交错**，两个 VM 同时打印时互相撕碎。

## 决定

1. **输入永不停**（H-249）：`console_rx_drain` 总是读物理 FIFO；焦点 VM 的环满时丢掉这个字节并计数（每 VM `rx_dropped`），
   所以 Ctrl-T 总能被看到。VM create 时清空它的 vUART 环与 `ris`（`vuart_reset(m)`，生命周期的 create 路径调用）。焦点仍允许切到
   不在运行的 VM（敲进去的字节进环，满了就丢；create 时清空）。`vm_list` 显示每个 VM 的 `rx_dropped`（不为 0 时）。
2. **输出不交错、非焦点 VM 带前缀**：焦点 VM（且 shell 不在前台）的字节照旧直通——交互不受影响；**非焦点 VM** 的输出按行缓冲
   （每 VM 128 字节），遇到 `\n` 或缓冲满时在打印锁内整行输出，前面加 `[vmN] `。焦点切到某个 VM 时，先把它缓冲里未成行的部分
   原样（不加前缀）吐出，再直通。EL2 shell 在前台时所有 VM 都算非焦点。这样后台 VM 的输出总是整行、可辨认来源；前台交互不变。
3. **转义**：Ctrl-T 已有（进 / 出 EL2 shell），保持；`vm_console N` 切焦点，保持。
4. **范围**：只改 hypervisor 的 vUART 与控制台（`dm/vuart.c`、`dm/console.c`、shell 的 `vm_list`）；不做 vUART 的波特率 / FIFO 级别语义。
   ponytail：前台 VM 的字节与后台整行之间仍可能在行中间相遇（后台一整行插进前台正在打的一行里）；需要时让后台行等前台的 `\n`。

## 关卡①修订（优先于上文）

1. **前缀会打破两个 `make test` 场景（blocker）**：`run_irqinj_test.sh` 用 `grep -qxF` 整行匹配（VM1 的 `IRQINJ VM1 masked`、`pt` 行，焦点
   切到 VM1 后 VM0 的行）；`check_s2perm_output.py` 的 `^SVM: s2perm survivor vm=1 …` 是锚定正则，幸存者 VM1 从不持焦点。**改**：
   irqinj 的 `wait_marker` 在 `grep -x` 前去掉 `^\[vm[0-9]+\] `；s2perm 的正则允许可选前缀，并给 `check_s2perm_output_test.py` 加带前缀的样例。
   vspi 与子串匹配的期望文件不受影响。
2. **吐出半行的时机**：gate、irqinj、vspi 都锚定在 `[hv] console: VMn` 行上等。“焦点” = `id == console_focus && !shell_active`；
   新焦点 VM 的半行只在 `[hv] console:` 那行 printk **之后**、`shell_active = false` **之后**吐出；Ctrl-T 退出 shell 时在
   `hv_shell_exit` 的 `"\n"` 之后吐出。
3. **TX 行缓冲的锁**：每个 vUART 一把 `tx_lock`（与 RX 的锁分开，RX 中断不必等 128 字节的输出）；锁序 `tx_lock` → `print_lock`；焦点
   判定在 `tx_lock` 内读；焦点切换取新焦点 VM 的 `tx_lock`、翻焦点、吐出半行、解锁。前缀与行用一次 `printk("[vm%u] %s")` 输出，不加新
   打印接口。缓冲满时补一个 `\n` 再输出（否则 gate 锚定的 `^\[hv\] PSCI:` 可能落在行中间）。
4. **`vuart_reset` 的位置**：直接调用合规（`common/vm/vm.c` 已调 `vuart_bus_init`，dm 层不在边界脚本的约束内）。只在 create 时清会
   漏掉 `vm_reset`（guest 的 SYSTEM_RESET 走这里，gate 里 VM2 的重启），destroy 后残留的 `imsc` 会让敲进 EMPTY VM 的字节仍往它 `virq_pulse`。
   **改**：create、reset、destroy 都在 `lc_lock` 内调用（`lc_lock` → vUART 锁，无反向路径），清环、`ris`、`imsc` 与 TX 缓冲。
   `tests/host/vm_lifecycle_test.c` 加桩并计数。
5. **RX 丢弃**：没有测试依赖旧的背压。丢弃时计数并直接返回、不 `virq_pulse`；删掉 `vuart_rx_has_room`（唯一调用者是 `console.c`），改
   `vuart.h` 的注释。gate 结束时断言丢弃为 0。
6. **`vm_list` 的丢弃数**：gate 的行正则以 `on(?:\s+\*)?\n` 结尾，行尾不能加东西——丢弃数打在表格之后另起一行。
7. **测试**：shell 场景可行（SVM 的 VM1 从不读 UART；QEMU 在物理 FIFO 上背压，300 字节无需节流；旧代码是天然的“受控红”）。预期丢弃数
   恰为 18（`post_attach_probe\r`）+ 300 − 255 = 63；载荷里不放 0x01（`mon:stdio` 转义）与 0x14。`vuart.c` 可以 host 测试：已有
   `tests/host/arch/percpu.h` 桩；桩掉 `console_putc` / `printk`（捕获）、`virq_claim` / `virq_pulse`、`mmio_bus_register`（拿到静态处理函数）；
   新目标 `build/host/vuart_test`。
8. 记录：后台行插进前台行的 ponytail 同样适用于 `hv> ` 提示符行（shell 在前台时后台 VM 的行可能接在 `hv> ` 后面）——今天已有，记录不修。

## 改动

| 位置 | 内容 |
|---|---|
| `hypervisor/dm/vuart.c`、`include/vuart.h` | `rx_dropped`、`vuart_reset`、TX 行缓冲与前缀、`vuart_take_focus(m)`（翻焦点、吐出半行） |
| `hypervisor/dm/console.c` | 不再因环满停读（Ctrl-T 的焦点交还在 `hv_shell_exit` 里） |
| `hypervisor/dm/hv_shell.c` | `vm_console` 与 `hv_shell_exit` 在各自最后一行之后调用 `vuart_take_focus`；`vm_list` 表后列出丢弃数 |
| `hypervisor/common/vm/vm_lifecycle.c` | create 时 `vuart_reset`（经已有钩子或直接调用，按 arch 边界规则选） |
| `tests/run_shell_test.sh`（`make test`） | 焦点切到不读输入的 VM1、连续 300 字节、Ctrl-T 仍进 shell、`vm_list` 报 VM1 恰好丢了 63 字节；VM1 的输出带 `[vm1] ` 前缀且整行 |
| host 测试 | TX 行缓冲（满行、`\n`、焦点切换吐出半行、前缀）、RX 满时丢弃计数、`vuart_reset` |
| `tests/run_linux_xvm_test.py` | 若有依赖后台 VM 原样输出的匹配，按前缀修正（gate 解析大多已按前缀过滤） |

```mermaid
flowchart LR
    RX["物理 RX（永不停读）"] -->|"Ctrl-T"| SH["EL2 shell 进 / 出"]
    RX -->|"焦点 VM，环未满"| RING["vUART 环 → 中断"]
    RX -->|"焦点 VM，环满"| DROP["丢弃，rx_dropped++"]
    TXF["焦点 VM 的 DR 写"] --> UART["物理 TX（直通）"]
    TXB["非焦点 VM 的 DR 写"] --> LB["行缓冲 128 B"] -->|"\\n 或满"| P["'[vmN] ' + 整行"] --> UART
```

## 设计模式

无新模式：控制台仍是 Mediator 的最小形态（一个仲裁点，`console.c`）；行缓冲是每个 vUART 的私有状态。放弃：ACRN 式“只显示焦点 VM、
后台输出全部缓冲到切换时”——会让所有依赖后台 VM 输出的 `make test` 场景与 Linux gate 改写，影响面大。

## 验收

- `make test`：上表 shell 场景；其余 32 项不变（SVM 输出的检查是子串匹配，前缀不影响）。
- `make test-linux` ×3：两个 VM 的串口在一个物理 UART 上切换交互（已有步骤）不变；VM1 后台输出带前缀不破坏解析。
- host：上表。

## 时间盒

1 天。
