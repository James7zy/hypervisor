# HV-030：release 构建关闭 EL2 console 与 shell

**状态**：已完成（2026-12-03）。关卡① 与关卡② 均由架构师批准。
**Linear**：H-181（HV-Extended）。**架构覆盖**：通用开关 + ARM（qemu_virt）。x86 的部分见“不做”。
**排期决定**（2026-12-03，架构师）：Intel-Core 卡在 `/dev/kvm` 上，期间按 HV-Extended 的建议顺序（HV-009 → HV-008 → HV-030 → …）取这张票。HV-008 已经核实后关闭。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。

## 现状（`git grep` 核实）

- `CONFIG_DEBUG_UART=y` 写在两个 defconfig 和 `hypervisor/Kconfig` 里，**没有任何代码读它**：开关名义上存在，实际不起作用。
- EL2 独占物理 PL011：
  - `boot/main.c` 调 `uart_init`；
  - `printk` 直接写 UART；
  - PL011 的 SPI 33 由 EL2 认领（`board_irq_owners_init`），在 `gic_init` 里配置，由 `irq_handler.c` 交给 `console_rx_drain`，再分给 shell 或获得焦点的 VM 的 vuart；
  - 每个 VM 的控制台都是 EL2 里的 vuart，输出经 `printk` 写到物理 UART。

## 决定

release 构建 = **不设 `CONFIG_DEBUG_UART`**。沿用这个已有的名字，不另造 `CONFIG_RELEASE`；Kconfig 里它的含义改成“hypervisor 使用物理 UART（console、shell、日志）”。新增 `qemu_virt_release_defconfig`。

### release 下 EL2 不碰物理 UART

| 位置 | debug（现状） | release |
|---|---|---|
| `boot/main.c` | `uart_init` | 不调 |
| `lib/print.c` | 写 UART | `printk` 什么都不输出 |
| `dm/console.c`、`dm/hv_shell.c` | 编进去 | 不编译 |
| `board_irq_owners_init` | EL2 认领 SPI 33 | 不认领，由 Service VM 的直通认领 |
| `gic_init` 3b | 把 SPI 33 配给 EL2 | 不配，由直通绑定时配置 |
| `irq_handler.c` 的 PL011 分支 | `console_rx_drain` | 不编译；SPI 33 走通用的 `ptdev_irq` 分支 |
| `vm_run` 的 `uart_rx_irq_enable` | 打开 RX 中断 | 不调 |
| `board.mk` 的 `pl011.o` | 链接进来 | 不链接：遗漏的 `uart_*` 调用会在链接时报错 |

panic 和错误日志在 release 下也就看不到了，这与 ACRN 的 release 构建相同。

### 物理 UART 交给 Service VM

这和 ACRN 的做法一致：release 下由 Service VM 使用物理串口。复用已有机制，不新造：

1. **MMIO**：VM0 的 `dev_win`（XL-003/ARM 的设备窗口）加 UART 那一页，Stage-2 直接映射，不再陷入。VM0 的 `vuart_base = 0`，表示没有 vuart，`vuart_bus_init` 跳过它。
   - `stage2_build.c` 原来禁止设备窗口落在 PL011 的 2 MB 陷入窗口里，因为 vuart 依赖这里的 fault。现在改为：只有当这个 VM 有 vuart（`vuart_base != 0`）时才禁止。
2. **中断**：SPI 33 用 HW=1 直通给 VM0（HV-019/ARM 的 `ptdev_assign`）。ARM 还没有静态直通的配置，照 x86 `cfg->arch.pt[]` 的样子，在 `vm_config_arch` 里加 `pt_spi[]`（电平、物理号与虚拟号相同），由 `vm_arch_create` 绑定。
   - 这份配置放在板级头文件 `BOARD_RELEASE_CONSOLE` 里：`.arch.pt_spi` 和 PL011 都是 ARM 的东西，不能写进通用的 `vm_configs.c`（ADR-0015 的边界检查）。
   - Service VM 不会单独销毁或复位（它复位就是整机复位），所以这个绑定只做一次。
   - 已知限制：绑定发生在 VM0 第一次 load 之前。如果此时线已经拉高，挂起状态会被 `vgic_init` 丢掉，SPI 33 就一直处于 active。QEMU 上 PL011 复位后 IMSC=0，所以没问题；换到真板（RK3588）时要重新看，`ptdev.c` 里的 `ponytail:` 注释写了这一条。
3. **其他 VM**：保留各自的 vuart，guest 驱动照常工作，不会因为缺设备而 fault。它们的输出经 `printk` 被丢掉；需要控制台的 User VM 用 DM 提供的 virtio-console（DM-007）。

GoF 对照：没有新模式。静态直通表与 x86 的 `arch.pt[]` 是同一种配置表做法；release 开关是编译期的条件编译。

### 不做

- **x86 release**：COM1 要交给 Service VM，需要放开 I/O 位图里的 0x3F8–0x3FF，再把 ISA 边沿中断 IRQ4 直通出去。`vm_arch_ptdev_bind` 现在只接受 GSI ≥ 16 的电平线，要改直通的中断模型。x86 的 defconfig 保持 `DEBUG_UART=y`，通用代码两种配置都能编译。记为已知缺口，随 AMD/Intel 的 Extended 批次。
- **Linux 的 release 门禁**：`test-linux` 断言了很多 `[hv]` 行和 shell 命令，release 下全部失效。release 的 Linux 只做一次手动冒烟（结果写在下文），门禁用 SVM 场景。
- **EL2 页表里的 UART 映射**：映射不算使用，保留。
- **`head.S` 的 `panic_early`**：它在 release 下仍会直接往 PL011 写 "!EL"。这条路径只在 hypervisor 没有从 EL2 进入时才走，那时还没有任何 VM，保留。
- **release 下 VM0 已有设备窗口的 profile**（`CONFIG_SVM_XVM2` 一族）：VM0 唯一的窗口已经给了 virtio，编译时用 `#error` 拒绝，不去扩展窗口表。
- **范围外的顺手修正**（架构师决定，记在这里）：给顶层 `Makefile` 加了 `.DEFAULT_GOAL := all`。之前 flags stamp 的规则排在最前面，裸 `make` 只编出第一个 object，不链接；本票写 release defconfig 时撞上了这个问题。只有一行，不另开票。

## 验证

- **新门禁 `test-qemu-release`（进 `make test`）**：
  - 构建：用 release defconfig，`HV_GUEST=svm`，独立的 `BUILD_DIR`。
  - 新 SVM 用例 `release`：VM0 的 guest 直接写物理 PL011，打开 TX 中断（`IMSC.TXIM`），经 vGIC 收到直通的 SPI 33，处理函数里清中断、deactivate。
  - 判定：输出里必须有 guest 的行，并且不允许出现任何 `[hv]` 行（`SVM_FORBID`）。
- **既有门禁**：`make test` 里其余 31 个场景（debug 构建）、`make host-test`、`make test-linux` 不变，全部通过。
- **变异**：
  - release 下仍调 `uart_init` / `printk` 仍输出：`[hv]` 行出现，门禁失败；
  - 不绑定 SPI 33：guest 收不到中断，门禁失败。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 通过；`stage2_build` 新增用例：没有 vuart 的 VM 可以把 UART 页设为设备窗口，有 vuart 的 VM 仍被拒绝 |
| `make test`（4 项静态检查 + 32 个 QEMU 场景） | 通过；新场景 `test-qemu-release` 输出里 0 行 `[hv]` |
| `make test-linux`（debug） | 通过（`Linux XVM PASS`） |
| release Linux 手动冒烟 | VM0 的 Linux 把物理 PL011 当作 ttyAMA0 驱动，shell 经直通中断收到输入并回显 `REL_SMOKE_42`；整段输出 0 行 hypervisor 日志 |
| 变异 1：`printk` 和 `uart_init` 打开 | 门禁失败（禁止行出现） |
| 变异 2：去掉 `pt_spi` | 门禁失败（没有收到中断） |
| 变异 3：`uart_init` 和 `uart_rx_irq_enable` 打开 | 门禁失败（IMSC 不为 0） |

镜像里的符号：release 构建中没有 `hv_shell*`、`console_rx_drain`，也没有 PL011 驱动的 `uart_init`、`uart_putc` 和 `uart_getc`。各 VM 的 `vuart_*` 仍保留。

**关卡② 审查**：独立审查子代理只读审查，没有阻断项。6 条意见全部采纳：
1. `CONFIG_SVM_XVM2` 下 release 会重复初始化 `.dev_win`：改为编译时 `#error`。
2. `ptdev.c` 的 `ponytail:` 注释已经过时：补上静态控制台 SPI 这个窗口，以及换真板时重新设计的条件。
3. `uart_init` 单独遗留时门禁看不出来：release 不再链接 `pl011.o`，遗留调用会在链接时失败。
4. `panic_early`：写进“不做”。
5. 注释里“复位时重新布置”的说法不对：改成 Service VM 只绑定一次。
6. `.DEFAULT_GOAL`：作为范围外的决定写进上面的“不做”。
