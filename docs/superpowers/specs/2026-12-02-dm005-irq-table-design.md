# DM-005/通用：DM 侧中断线分配表 —— 设计

> 2026-12-02。Linear [H-231](https://linear.app/jamestam/issue/H-231)（父票 DM-005 / H-134，批次 DM-Core 动态部分）。
> 前提：[ADR-0033](../../adr/0033-generic-virq-core.md)（hypervisor 的 virq 线与源所有权）、
> [ADR-0034](../../adr/0034-arch-neutral-hypercall-abi.md)（`HC_VM_IRQLINE`）、[ADR-0039](../../adr/0039-dm-builds-arm-guest-device-tree.md)（布局）。
> 阻塞 DM-005/ARM（H-238，把分到的线写进 DM 生成的设备树）。关卡①评审 approve with changes（2 major、4 minor），已并入。

## 现状与问题

DM 的中断线是散落的常量：`testdev.c` 的 `VTEST_IRQ 97`、`main.c` 的 `VCON_IRQ 98`，与 VM1 的 DTS 一一手对。DM-005/ARM
要给 DM 拉起的 VM2 挂设备并把中断写进 DM 生成的设备树，到那时“哪条线给了谁”必须有一个地方回答，否则两个设备拿到
同一条线只会在注入时被 hypervisor 以 EINVAL 拒绝（源所有权，ADR-0033），或更糟——同源（都是 DM）不会被拒，两台设备
静默共用一条边沿线。

## 决定

1. **一张按 VM 的分配表**（ACRN `pci_irq_reserve / pci_irq_use / pirq_alloc_pin` 的思路，去掉 INTx 共享——virtio-mmio
   的线不共享）：`devicemodel/core/irq.c`，`struct dm_irq_table { base, count, used 位图 }`，放进 `struct vmctx`。
   - `irq_table_init(t, base, count)`：DM 可分的 gsi 段，由 arch 的布局给：`GUEST_VIRTIO_GSI`（97）起
     `GUEST_VIRTIO_SLOTS`（32）条；`count` 为 0 或大于 64（位图宽度）返回 `-EINVAL`。DM 通用代码只用这两个常量，
     SPI ↔ INTID 的换算（`GUEST_VIRTIO_GSI == GUEST_VIRTIO_SPI + 32`）只在 arm64 的布局头里，由 host 测试守住。
     段的边界：在 VM0 的 upcall 线 96 之上、`VIRQ_MAX` 1024 之下；VM1 的 DTS 用的 97 / 98（SPI 65 / 66）恰是布局的
     槽 0 / 1——将来 DTS 改了，表现为 `irq_reserve` 失败而不是静默错配。
   - **线与槽是同一个资源**（ADR-0039 规则 1：槽 n ↔ SPI 65 + n）：`irq_alloc` 就是槽分配器，DM-005/ARM 由分到的线
     推出窗口 `ipa = GUEST_VIRTIO_BASE + (gsi − GUEST_VIRTIO_GSI) × GUEST_VIRTIO_STRIDE`，不另建第二张表。
   - `irq_reserve(t, gsi)`：占用一条指定的线（静态 VM 的 DTS 已经写死的线；将来 DM 绑直通中断的虚拟线）。已占 →
     `-EBUSY`，段外 → `-EINVAL`。
   - `irq_alloc(t, &gsi)`：段内最低的空闲线；满 → `-ENOSPC`。
   - 不做 `irq_free`：DM 今天没有设备注销路径（virtio-mmio 无 deinit）；第一个注销路径出现时一起加。
   - 表在 `vm_open` 之后初始化一次（`main.c`），静态、`--launch-test`、`--kernel` 三条路径都有它。
   gsi 就是 HSM `SET_IRQLINE` 的 `virq`（ADR-0034：目标 VM 的线号，arch 再映射到自己的控制器）；DM 通用层不认识 SPI。
2. **现有设备改走表**：两处保留——`testdev_init`（`hw/testdev.c`，它持有 `VTEST_IRQ`）与 `main.c` 注册 vcon 之前
   （`VCON_IRQ`）。VM1 的 DTS 写死 97 / 98，静态 VM 只能保留、不能分配；失败则设备注册失败（今天不会失败，失败分支由
   host 测试覆盖）。不放进 `virtio_mmio_init`：DM-005/ARM 的分配路径会重复占用。行为与线号不变（Linux gate 照旧）。DM 拉起的 VM 用 `irq_alloc`
   归 DM-005/ARM（它同时把线写进设备树）。
3. **注入**：继续用已有的 `vm_set_gsi_irq`（`irqline(vm, gsi, level)`，XL-010）。
4. **不做 / 范围修订**（记入 Linear）：
   - **MSI**：`HC_VM_INJECT_MSI` 已在 ABI 里保留但答 `HC_ENOSYS`（没有任何 arch 投递 MSI：ARM 没有 ITS 模型，x86 未开工）。
     现在加 DM 封装与 HSM ioctl 是没有被测过的死代码。ponytail：第一个能投 MSI 的 arch（GICv3 ITS 或 AMD vLAPIC）接入时，
     与它的 hypervisor 一侧一起加 `vm_inject_msi`。
   - **XL-004 所有权表**：它管的是**物理**中断归属，DM 模拟设备用的是**虚拟**线，两者不冲突；真正的冲突源是同一 VM 的
     虚拟线被别的源占用。DM 的段与 hypervisor 自用的线（vuart 33、upcall 96 只在 VM0）按布局不重叠；直通绑定的虚拟线
     今天由 `hsm_test` 而不是 DM 绑定。DM 开始绑直通中断时（`SET_PTDEV_INTR`），先用 `IRQ_OWNER` 查物理线、再
     `irq_reserve` 虚拟线——归那张票（DM-012 / 直通）。hypervisor 注入时的源所有权检查仍是最后一道关。

## 设计模式

- 选用：无新模式；表是普通的位图分配器（ACRN `irq_counts` 的简化）。
- 放弃：按 arch 的 Strategy（段由 arch 给一个 `(base, count)` 即可，不需要函数指针）；Object Pool 的一般化（只有线号）。

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/core/irq.c`、`include/irq.h`（新） | 决定 1 |
| `devicemodel/include/vmmapi.h` | `struct vmctx` 加 `struct dm_irq_table irqs` |
| `devicemodel/arch/arm64/guest_layout.h` | `GUEST_VIRTIO_GSI 97`、`GUEST_VIRTIO_SLOTS 32` |
| `devicemodel/core/main.c`、`hw/testdev.c` | `vm_open` 后初始化表；`VTEST_IRQ` / `VCON_IRQ` 先 `irq_reserve` 再注册 |
| `tests/host/irq_table_test.c`（新） | 分配从最低起、保留的线被跳过、重复保留 `-EBUSY`、段外（`base − 1`、`base + count`）`-EINVAL`、满 `-ENOSPC`、`init` 的 `count` 为 0 / 大于 64 拒绝；`GUEST_VIRTIO_GSI == GUEST_VIRTIO_SPI + 32` |
| `Makefile` | DM 与 host 测试加 `irq.c` |

```mermaid
classDiagram
    class vmctx {
        fd
        vmid
        ram / ram_gpa / ram_size
        irqs : dm_irq_table
    }
    class dm_irq_table {
        base
        count
        used : uint64 位图
        irq_reserve(gsi)
        irq_alloc(&gsi)
    }
    vmctx *-- dm_irq_table
    testdev ..> dm_irq_table : reserve 97
    virtio_console ..> dm_irq_table : reserve 98
    dm_irq_table ..> vm_set_gsi_irq : 线号即 HSM virq
```

## 验收

- host：`irq_table_test`（上表）。
- `make test-linux` 不变（test-dev 与 vcon 的线号仍是 97 / 98）；`make test` 不受影响（只改 DM）。

## 时间盒

半天。
