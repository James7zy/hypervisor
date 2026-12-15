# x86 guest 的平台描述：精简 ACPI、COM1 DSDT、0xCF9 复位，镜像由 loader 暂存

> **Status:** Accepted（架构师，2026-12-02；随 HV-054 片 L1–L3 的 gate ① / ② 评审定下）。**归属:** HV-054（[H-258](https://linear.app/jamestam/issue/H-258)），批次 AMD-Core。
> **前提:** [[0032-multi-arch-targets-and-selection]]、[[0033-generic-virq-core]]；ARM 的对应物是 [[0039-dm-builds-arm-guest-device-tree]]（guest DTB）。

x86 Linux 不读设备树，它要靠固件告诉它平台的样子。这些信息包括内存图（e820）、CPU 和中断控制器（ACPI MADT），以及串口、复位方法、有没有 PIC / PIT / CMOS。hypervisor 没有 BIOS，也没有 UEFI，这些都得自己造。可选的路很多：完整 PC（PIC、PIT、RTC、8042、PCI）；BIOS 加 MP 表；UEFI；或者最小的 ACPI。选哪条，决定了要模拟多少设备，也决定了 AMD 的设备模型（AMD-DM）以后给晚启动的 VM 造什么。

**Decision:** 静态 Linux VM 由 hypervisor 在 `vm_arch_create` 里写一套 **HW-reduced ACPI** 平台描述（`arch/x86/guest/x86_boot.c`），按 32 位启动协议进入。平台约定是：
- 表：RSDP v2、XSDT、FADT v6、MADT、DSDT。
  - FADT 带 HW_REDUCED，不报 VGA 和 CMOS（DM 拉起的非实时 VM 自 2026-12-16 起报 CMOS，见文末修订）。
  - MADT 列出每个 vCPU 的 LAPIC 和一个 IOAPIC（0xFEC0_0000，GSI 0），外加 ISO 4→4。
  - DSDT 里只有 `\_SB.COM1`（PNP0501，I/O 0x3F8，IRQ 4）。
- 内存图：e820 三段——低端 RAM、BIOS 洞（ACPI 表在 0xE0000）、1 MB 以上 RAM。
- 复位：FADT 的 `RESET_REG` 指向 SystemIO 0xCF9，写 6。命令行**必须带 `reboot=acpi`**：HW-reduced 加上内核的 `CONFIG_EFI` 会让 Linux 先走 EFI、再走 BIOS 重启，那样永远写不到 0xCF9。
- 0xCF9 上带 RST_CPU（bit 2）的写，等同于 arm64 的 PSCI SYSTEM_RESET：整个 VM 停下（`vm_guest_stop`），投递 `VM_LIFELINE_GUEST_RESET`，**不重建**。
- 镜像：bzImage 和 initramfs 由 QEMU loader 暂存在 VM 自己的 RAM 里（GPA 64 MB / 128 MB）。hypervisor 在创建时把它们放到位，此后不再读。命令行最后追加 `tsc_early_khz=` 和 `hv.vm=N`。

```mermaid
flowchart LR
    subgraph RAM["Linux VM 的 RAM（GPA）"]
        BP["0x10000 boot_params<br/>e820 · acpi_rsdp_addr"]
        CL["0x20000 命令行<br/>… reboot=acpi tsc_early_khz hv.vm"]
        ACPI["0xE0000 RSDP→XSDT→FADT/MADT/DSDT"]
        K["16 MB 保护模式内核"]
        ST["64 MB bzImage / 128 MB initramfs<br/>（loader 暂存，只在创建时读）"]
    end
    CREATE["vm_arch_create<br/>x86_boot_build"] --> BP & CL & ACPI & K
    ST --> CREATE
    G["guest: outb(6, 0xCF9)"] --> STOP["vm_guest_stop<br/>+ lifeline GUEST_RESET"]
    STOP --> SVC["Service VM 决定后续<br/>（HSM 经 upcall 收到，见文末修订）"]
```

## Considered Options

- **HW-reduced ACPI + COM1 DSDT（选用）**：只需要 vLAPIC、vIOAPIC、16550 和一个复位端口。Linux 不再找 PIC、PIT 和 8042。COM1 要写进 DSDT，因为精简模式下没有预分配的 legacy IRQ，`request_irq(4)` 会失败。
- **完整 PC 平台**：被否。要模拟 8259、8254、RTC、8042 和 PCI 主桥，工作量是现在的数倍，而且这些设备的语义 AMD-DM 以后还要再接管一遍。
- **MP 表 / BIOS**：被否。Linux 只把它当后备；它也给不出复位寄存器，给不出 HW-reduced 这层“无 legacy 设备”的声明。
- **UEFI（OVMF 之类）**：被否。要带一整套固件和它的 PCI 依赖，启动慢；在静态 VM 上没有收益。
- **复位时从暂存区重建**：被否。暂存区在 e820 里是 RAM，guest 运行后可以改写它，从那里重建就跨过了信任边界。要重新启动，就要把镜像暂存在任何 VM 之外，或者由设备模型重新拷入。
- **8042 / 三重故障复位**：不做。有 `reboot=acpi` 时 Linux 只写 0xCF9。三重故障仍是 SHUTDOWN 退出，只停下那个 vCPU。

## Consequences

- 静态 x86 Linux VM 停下后就一直停着，直到 AMD-DM 能重新拷入镜像。`vm_reset` 不重建，今天只有测试 guest 的生命周期超级调用用它。
- 关机没有路径：DSDT 没有 `\_S5`，`poweroff -f` 会变成 HALT。所有 vCPU 停在 `cli; hlt`，`vm_list` 显示 on。要做就加 `\_S5` 和 `SLEEP_CONTROL_REG`。
- CMOS RTC 端口是空的，读回全 1。`mc146818_get_time` 会空等 1000 ms 的 guest 时间，然后打印 `Unable to read current time from RTC`。真机上也一样；要消掉，就让 0x70 / 0x71 给一个最小应答（DM 拉起的非实时 VM 已由 DM 的 vRTC 应答，见文末 2026-12-16 修订）。
- 命令行是一个常量（`svm.c`），只有 `hv.vm=` 随 VM 变化。两个 VM 需要不同参数时，把它移进 `vm_config_arch`。
- AMD-DM 给晚启动的 VM 造平台时，沿用同一套表和约定，像 ARM 的 DM 沿用 ADR-0039 的 DTB 一样。`x86_boot_build` 是纯函数，设备模型可以直接复用。

**修订（2026-12-02，HSM-007/AMD）**：VM 配置里有 upcall 线（`upcall_irq`，今天只有 Service VM）时，DSDT 在 COM1 之后再接一段 `Scope (\_SB) { Device (HSM0) }`：`_HID "HYPR0001"`，`_CRS` 是一个扩展 `Interrupt (Consumer, Edge, ActiveHigh, Exclusive)`，GSI 取 `upcall_irq`（qemu_pc 为 23）。扩展 `Interrupt()` 描述符在任何 GSI 上都按写的触发方式生效（COM1 的 `IRQNoFlags()` 才需要 ISO）；选 16 以上只是避开 ISA 的 0–15 和以后 PCI INTx 常用的 16–19。`HYPR` 不是注册过的 ACPI 厂商 ID：格式合法，Linux 不查注册表，这个 ID 只在本 hypervisor 里用。HSM 模块按 `_HID` 找到它，取 ACPI 为它创建的 platform 设备的 IRQ。它是 ARM 上 DTB 里 `hyper,hsm` 节点的对应物，但只出现在 Service VM 的表里。设计见 [HSM-007/AMD spec](../superpowers/specs/2026-12-02-hsm007-amd-design.md)。

**修订（2026-12-02，DM-004/AMD）**：DM 创建的 x86 guest（VM2）沿用本 ADR 的低端固定位置（boot_params、命令行、ACPI 表、16 MB 内核、e820 三段），差别如下：
- RAM 是 128 MB，等于 `vm_configs[2]` 的窗口；
- 镜像暂存在 64 MB / 96 MB（静态 VM 是 64 MB / 128 MB）；
- 另有 PCI MMIO 洞 [0xC000_0000, 0xFEC0_0000)，由 `PCI0._CRS` 描述（DM-014/AMD）。

DM 的副本在 `devicemodel/arch/x86/guest_layout.h`，与 ADR-0039 规则 1、4 相同：两边各写一份，由 host 测试 `x86_guest_layout_test` 逐项对照，并用这份布局跑 `x86_boot_build` 检查 e820。Service VM 在自己的 GPA 0xFE00_0000（`BOARD_IO_REQ_IPA`）起每 VM 映射一页 io_req 页。设计见 [DM-004/AMD spec](../superpowers/specs/2026-12-02-dm004amd-x86-guest-layout-design.md)。

**修订（2026-12-02，DM-002/AMD）**：DM 直接编译 `hypervisor/arch/x86/guest/x86_boot.c` 来装载 VM2，不拷贝，也不抽库；它的 `<types.h>` 用 `-idirafter` 找到，以免遮住 libc 的头文件。这是 ADR-0039“两边不共享头文件”的例外，换来的耦合是：`x86_boot.c` 只能包含 `<types.h>`，它一改 DM 就要重编；x86 gate 镜像里带着 DM 二进制，所以 `devicemodel/` 或 `x86_boot.c` 的任何改动都要重建并重新钉镜像，gate 才会测到；`host-test` 会构建 `dm-x86`，以便及早发现。VM2 的 RIP 来自 `BOARD_DM_VM_ENTRY`（16 MB），RSI 来自 `bootinfo_ipa`（boot_params）。DM 的默认命令行与静态 VM 相同（含 `reboot=acpi`），`tsc_early_khz=` 取自 Service VM 自己的命令行。见 [DM-002/AMD spec](../superpowers/specs/2026-12-02-dm002amd-x86-bzimage-load-design.md)。

**修订（2026-12-02，DM-014/AMD）**：上面“关机没有路径”的缺口已补上。
- 每个 Linux VM 的 DSDT 都有 `\_S5`，FADT 都有 `SLEEP_CONTROL_REG` / `SLEEP_STATUS_REG`（SystemIO 0x600 / 0x601）。`poweroff` 写 `SLP_TYP` 5 加 `SLP_EN`，hypervisor 停下 VM 并在生命线上报 GUEST_OFF。
- 配置了 PCI 窗口的 VM（DM 的 VM2）另有 `\_SB.PCI0`（PNP0A03），`_CRS` 写出总线 0–255、CF8–CFF 和那个窗口（在 RAM 之上、I/O APIC 之下）。`_PRT` 属于 DM-005/AMD。
- 没有 I/O 窗口：DM 的 PCI 设备只能用 MMIO BAR（modern virtio-pci）。要用 I/O BAR 的设备，得先加一个 WordIO 窗口。
- 见 [DM-014/AMD spec](../superpowers/specs/2026-12-02-dm014amd-x86-acpi-design.md)。

**修订（2026-12-02，DM-005/AMD）**：PCI0 有了 `_PRT`。
- 总线 0 的 32 个插槽，INTA–INTD 直接写到 GSI 16–19：GSI = 16 + (插槽 + 引脚) % 4，电平、低有效。没有 link 设备，因为没有 8259。
- 映射只有一份，是 `x86_boot_intx_gsi`。DM-006/AMD 的设备拉线也将用它。
- 见 [DM-005/AMD spec](../superpowers/specs/2026-12-02-dm005amd-x86-intx-routing-design.md)。

**修订（2026-12-16，DM 的 CMOS RTC）**：`x86_boot_cfg` 多一个 `rtc` 开关。打开时 DSDT 末尾追加 `\_SB` 下的 PNP0B00（IO 0x70–0x71，没有 IRQ），FADT 的 IAPC_BOOT_ARCH 清掉“没有 CMOS RTC”，CENTURY 写 0x32。只有 DM 为非实时 VM 打开（launch.c `.rtc = !ctx->rtvm`），0x70–0x71 由 hypervisor 转发给 DM 的 MC146818 模型；静态 VM 与实时 VM 的表与之前逐字节相同，上面“CMOS RTC 端口是空的”对它们仍然成立。见 [spec](../superpowers/specs/2026-12-16-x86-vrtc.md)、[报告](../reports/2026-12-16-x86-vrtc.md)。
