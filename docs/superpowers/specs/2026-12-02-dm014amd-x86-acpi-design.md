# DM-014/AMD：x86 guest 的 ACPI 表加上 PCI 主桥与关机路径

**状态**：gate ① / ② 合并评审通过（见文末），修改已并入。
**Linear**：H-265（父票 DM-014）。**时间盒**：半天；超出部分记为已知缺口，转出口票 HV-056（H-269）。

## 目标

DM 为 VM2 生成平台描述：沿用 ADR-0042 的 HW-reduced ACPI，再加上 PCI 主桥和关机路径。guest 写 0xCF9 送 GUEST_RESET，写 `SLEEP_CONTROL_REG` 送 GUEST_OFF，DM 据此重启或销毁。这一项补上 ADR-0042 记下的“`poweroff` 变成 HALT”的缺口。

## 改动

| 位置 | 内容 |
|---|---|
| `hypervisor/arch/x86/guest/x86_boot.{h,c}` | FADT 加 `SLEEP_CONTROL_REG` / `SLEEP_STATUS_REG`（SystemIO 0x600 / 0x601）；DSDT 加 `\_S5`（所有 VM）和 `\_SB.PCI0`（配置给了 PCI 窗口时）；`x86_boot_cfg` 加 `pci_mmio_base` / `pci_mmio_size`，窗口压到 RAM 或越过 I/O APIC 时返回 -2 |
| `hypervisor/arch/x86/svm/svm.c` | 每个 VM 注册睡眠端口：写 `SLP_EN` 且 `SLP_TYP` = 5 时调用 `vm_guest_stop(GUEST_OFF)` |
| `devicemodel/arch/x86/launch.c` | 把布局里的 PCI 洞交给 `x86_boot_build` |
| `tests/host/x86_boot_test.c` | 睡眠寄存器、`_S5` 字节、`PCI0` 全部 98 字节（用一个与模板不同的窗口）、四种被拒的窗口、一个贴着边界的合法窗口 |
| `tests/run_x86_linux_test.py`、`tests/x86-linux-gate.sha256` | 第一个 VM2 由它自己 `poweroff -f` 结束，第二个 VM2 由 DM 收到 SIGINT 结束；检查 PCI0 的窗口；`FORBIDDEN` 加上 `ACPI Error`，三个 VM 都查；重钉 initramfs（DM 二进制变了） |
| `docs/adr/0042-…`、`docs/reference/x86/architecture-x86.md` | 修订与说明 |

## 决定

### D1 复用 `x86_boot_build` 写表的代码

- 票上要求“尽量复用，不重写一份”。DM 已经把 `x86_boot.c` 原文件编进去了（DM-002/AMD），所以新表项直接加在这里。静态 VM 和 DM 的 VM 共用同一份写表代码。
- GoF 对照：没有新结构。按配置决定 DSDT 是否附加一段 AML，与 HSM-007/AMD 的 HSM 设备是同一种做法：一段 iasl 编出的模板，再在已知偏移处填入数值。
- 放弃的方案：
  - DM 自己写一套 ACPI 表：两份会漂移，也违背票面要求；
  - 引入 AML 生成器：为三段固定的 AML 不值得。

### D2 `_S5` 和睡眠寄存器给所有 Linux VM

- ADR-0042 的缺口是所有 x86 Linux VM 共有的，所以静态 VM0 / VM1 也一起得到 `_S5` 和睡眠寄存器：它们 `poweroff` 后停下，生命线收到 GUEST_OFF。
- Linux 在 HW-reduced 模式下关机走 `acpi_hw_extended_sleep`：向 `SLEEP_CONTROL_REG` 写 `(SLP_TYP << 2) | SLP_EN`，这里 SLP_TYP 来自 `\_S5` 的 5。它要求 FADT 同时给出两个睡眠寄存器的地址，否则 `pm_power_off` 不会用 ACPI。
- 端口选 0x600 / 0x601：hypervisor 拦截所有端口，这两个端口没有别的用途。状态寄存器读出 0，写入被丢弃。0x600 也是 QEMU q35 上 ICH9 的 PMBASE，只有将来把宿主端口直通给 Service VM 时才需要重新选。
- hypervisor 只认 `SLP_EN` 加 `SLP_TYP` = 5，其余的写都丢弃。没有 S1–S4，因为 DSDT 只有 `\_S5`。

### D3 `PCI0` 只给配置了窗口的 VM

- 只有 DM 的 VM2 有 PCI 窗口（DM-004/AMD 的洞 [0xC000_0000, 0xFEC0_0000)）。静态 VM 运行 `pci=off`，不给它们 PCI0。
- `_CRS` 内容：
  - 总线 0–255；
  - CF8–CFF，配置空间端口，访问本身是 DM-012/AMD 的事；
  - 一个 32 位内存窗口。
- 这个窗口必须由 `_CRS` 写出：Linux 自己从 e820 空洞推出的 PCI 起点在 128 MB（DM-004/AMD 的交接）。gate 里 Linux 打印 `root bus resource [mem 0xc0000000-0xfebfffff window]`，与布局一致。
- `x86_boot_build` 检查窗口：必须在 RAM 之上、I/O APIC（MADT 里的 0xFEC0_0000）之下，且不回绕。AML 里存的是 u32（gate ① F5 把上限从 4 GB 收紧到 I/O APIC）。
- 不写 `_PRT`：开工时记在 Linear 上的决定，它归 DM-005/AMD。
- 不写 I/O 窗口：virtio-pci（modern）只用 MMIO BAR。这约束了 DM-006/AMD：transitional / legacy 设备（BAR0 是 I/O）会得到 “BAR 0 not assigned”。所以要么只用 modern 设备，要么到那时加一个 WordIO 窗口。

### D4 VM2 仍运行 `pci=off`

- 配置空间访问在 DM-012/AMD 之前不存在。所以 VM2 的默认命令行不变，Linux 会打印 `PCI: Fatal: No config space access function found`，但根桥和窗口照样登记。去掉 `pci=off` 是 DM-012/AMD 的事。

## 时序

```mermaid
sequenceDiagram
    participant G as VM2 的 Linux
    participant HV as hypervisor（svm.c）
    participant HSM as HSM（VM0）
    participant DM as hyper-dm（VM0）
    G->>HV: OUT 0x600, (5 << 2) | 0x20（_S5）
    HV->>HV: sleep_port：vm_guest_stop(GUEST_OFF)，所有 vCPU 停下
    HV->>HSM: 生命线事件（upcall GSI 23）
    HSM->>DM: eventfd
    DM->>HSM: VM_QUERY：事件 = GUEST_OFF
    DM->>HSM: PAUSE、等静默、DESTROY
    DM-->>DM: 退出码 0
```

## 验证

- host 测试 `x86_boot_test`（141 项）检查：
  - 两个睡眠寄存器；
  - `_S5` 的字节；
  - `PCI0` 全部 98 字节，用 [0xD000_0000, 0xE000_0000) 这个窗口，偏移填错就会对不上；
  - DSDT 长度与校验和；
  - 三种被拒的窗口：压到 RAM、超过 4 GB、回绕。
- `iasl -d` 反汇编 `x86_boot_build` 给 VM2 写出的 DSDT、FACP、APIC：没有错误，内容与模板一致（一次性检查，不进 gate）。
- `make test-x86-linux`，评审修改之后连跑 3 次（结果见文末“评审”一节）：
  - VM2 有 `ACPI: PCI Root Bridge [PCI0] (domain 0000 [bus 00-ff])` 和 `root bus resource [mem 0xc0000000-0xfebfffff window]`（gate 断言后者），三个 VM 都没有 `ACPI Error`；
  - `poweroff -f` 后 hypervisor 打印 `VM2 power-off (S5)`，DM 打印 `powered off`、`destroyed`，退出码 0；
  - 第二个 VM2 用同一个槽位重新创建，打印内核日志后 DM 收到 SIGINT：退出码 0，`destroyed`。
- 回归：评审之前，`make test`、`make test-linux`、host-test、`test-x86` 7/7、`check-arch-boundary`、`test-x86-stub` 都已跑绿。之后对 x86 一侧重跑。arm64 不受影响：本票没有改动 arm64 的代码，arm64 的 DM 二进制也没变。

## 不在本票

- `_PRT`（DM-005/AMD）；
- 配置空间访问和去掉 `pci=off`（DM-012/AMD）；
- MSI / MSI-X 的描述；
- 从 host ACPI 裁剪（真机阶段）；
- VM2 的 `reboot` 检查（HV-056）。0xCF9 送 GUEST_RESET 早已存在（HV-054），DM 的复位循环也已存在（DM-002/AMD）。

## 已知限制

- 静态 VM 关机后停在那里。没有 DM 会重新拉起它们，与复位后的行为相同（ADR-0042）。Service VM 关机时，它拉起的 VM2 会在没有 DM 的情况下继续运行；以前关机变 HALT 时也是如此，只是现在这是一条明确的路径。
- `sleep_port` 只有正向检查（gate 里的 S5）。“`SLP_EN` 但 `SLP_TYP` 不是 5”和“写 0x601”被丢弃，没有测试，与 `reset_port` 的先例相同（gate ① F7）。

## 评审（独立子代理，gate ① 与 gate ② 合并，2026-12-02）

代码小，所以设计和代码由同一个评审者在一份报告里分开看。
- gate ①：approve with one required change（F1）。
- gate ②：approve，0 个阻断、0 个主要。

评审者自己用 iasl 编译了注释里的 ASL，与数组逐字节相同，偏移 80 / 84 / 92 正确；在 ASan / UBSan 下跑了 `x86_boot_test`；对照 Linux 源码核对了 `hwesleep` 的关机路径。

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 主要 | gate 改成 `poweroff` 后，就没有任何检查覆盖“DM 收到信号时停下正在运行的 VM2” | 再拉起第二个 VM2（顺带检查销毁后能重新创建），看到内核日志后发 SIGINT，`wait` 退出码 0、`destroyed` |
| 2 | 次要 | 没有断言 PCI0 的窗口 | 断言 `root bus resource [mem 0xc0000000-0xfebfffff window]` |
| 3 | 次要 | 切到 VM2 后没等提示符就打字 | 抽出 `prompt()`，切过去后先等 `# ` |
| 4 | 次要 | `ACPI Error` 只查了 VM2，VM0 / VM1 的表也变了 | 加进 `FORBIDDEN`，三个 VM 都查 |
| 5 | 次要 | 窗口可以盖住 I/O APIC / LAPIC | 上限改为 MADT 用的 `IOAPIC_GPA` |
| 6 | 次要 | 两个边界变异存活 | 加一个从 RAM 末尾一直到 I/O APIC 的合法窗口 |
| 7 | 次要 | `sleep_port` 的丢弃分支没有测试 | 接受，记入“已知限制” |
| 8 | 次要 | “不写 I/O 窗口”约束 DM-006/AMD | D3 与 ADR-0042 写明 |
| 9 | nit | 窗口检查插在别的注释和代码中间 | 已挪 |
| 10 | nit | architecture-x86 还写着“DSDT 里只有 COM1” | 已改 |
| 11 | nit | 0x600 也是 q35 的 PMBASE | D2 写明 |
| 12 | nit | Service VM 关机后 VM2 无人服务 | 记入“已知限制” |

提交顺序：`x86_boot_test` 的修改必须和 `x86_boot.c` 放在同一个提交里（这是提交粒度规则允许的“生产代码连同它的测试”），否则那个提交的 host-test 是红的。
