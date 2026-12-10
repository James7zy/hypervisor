# HV-064 ARM：根端口后面设备的 INTx 直通（2026-12-10）

HV-064（Jira HV-276）ARM 列剩下的一项。前两片见
[桥后直通](2026-12-09-hv064-arm-bridge-pt.md)、[guest BDF 与 MSI](2026-12-09-hv064-arm-b-guest-bdf-msi.md)。

## 背景（已核实）

- 运行期直通的 INTx 由 DM 绑定：`guest_pt_intx` 按 BDF 算出线号（bus 0 的槽位的 INTA），再走
  `HC_PTDEV_ASSIGN(phys, virq, LEVEL)`。根端口后面的设备 `guest_pt_intx` 返回 `-ENOENT`，DM 打出
  `INTx: none, MSI only`：DM 只知道主机 BDF，不知道它在哪个端口后面，也不知道 VM 在哪个槽位看到它。
- `pci_vdev_write` 对“不在主机 BDF 上被看到”的设备强制写 INTx Disable：它端口的线可能是别的 VM 的。
- 这两点合起来，根端口后面的设备只能用 MSI。RK3588 上每个 PCIe 端点都在根端口后面，而板上的 vITS
  还没验证，INTx 是那里的退路。

## 设计

- **D1 ABI**：`HC_PTDEV_ASSIGN` 的 flags 追加 `HC_PTDEV_PCI`（bit 1）。置位时 a2 是目标 VM 持有的 PCI 功能的 BDF，
  a3 必须为 0，且必须同时置 `LEVEL`。物理线与目标的线由 hypervisor 按板子定：只有它知道端口拓扑和 VM 看到的槽位。
  错误码：功能不是目标的或参数不对，返回 EINVAL；功能没有 INTx（Interrupt Pin 为 0，VF 也是 0），返回 ENODEV。
  - 按 ADR-0035 2026-12-04 修订的先例，这次**不升 minor**。
    - 旧 hypervisor 对未知 flag 回 EINVAL，DM 在绑定时就知道，不会静默错用。
    - HSM 原样转发 flags，所以不用改 hsm.ko。
  - x86 不支持这个 flag，返回 EINVAL：x86 的 DM 自己算线。
- **D2 arm64**：新增 `pt_pci_dev_intx(m, bdf)`，挂在新的 arch 钩子 `vm_arch_dev_intx` 下。逻辑：
  - 槽位找 m 持有的这个功能，读它的 Interrupt Pin `p`（1–4）。
  - 算出物理线：主机侧的槽位 `s` 是端口的槽位（bus 0 的设备就是它自己的槽位），也就是 `guest_bdf` 给的 vBDF 的槽位。
    端口下面只有设备 0（`pt_check`），按 PCI 的 swizzle，设备 0 的 pin 不变。所以物理线是
    `BOARD_PCIE_INTX_SPI + (s + p - 1) % 4`（QEMU virt 的 interrupt-map）。
  - 目标 VM 在同一槽位看到这个功能（`guest_bdf`），DM 建的 interrupt-map 与板子相同，所以 virq 等于物理线。
  - `ptdev_assign(m, line, line, level)` 成功后，把线号记在 vdev 的 `intx` 里，然后打印一行。
  - 根端口后面 device 号不为 0 的功能（ARI 的 7 号以后）返回 ENODEV：swizzle 会挪它的 pin，公式不成立。
  - deassign 时，如果绑过就释放；destroy 由 `ptdev_release_vm` 释放。
  - 公式放在各板的 `board.h`（`BOARD_PCIE_INTX(s, p)`）。RK3588 定义为 0，即“没有 INTx”：它的 INTx 走控制器自己的
    legacy 中断，由板上的直通工作（HV-292）补齐。
- **D3 vdev**：“搬了位置”的功能，只有当 `intx` 记的线**此刻**仍绑在它的 VM 上（`ptdev_bound`）时才不强制 INTx Disable。
  原因（端口的线可能是别的 VM 的）不变。这里查的是当前状态，不是绑定那一刻：Service VM 的 `HC_PTDEV_RELEASE`
  或 reset 时重绑失败都会让线离开这个 VM，之后照旧强制。锁序 `vdev_lock → ptdev_lock`，与 MSI 相同。
- **D4 DM**：`guest_pt_intx` 返回 `-ENOENT`（根端口后面）时，改用 `HC_PTDEV_PCI` 绑定。
  返回 ENODEV 仍打出 `INTx: none, MSI only`（VF 就是这种情况），成功则打出 `INTx: the hypervisor's line, bound`。
  其他拒绝（旧 hypervisor 的 EINVAL、线已归别人）打出 `INTx: refused (...), MSI only` 后照常启动：设备里的 INTx 仍被强制关着，
  行为与这一片之前相同。
- **D5 门禁**：`LINUX_QEMU_ARGS` 加根端口 `rp7`（00:07.0）和它下面的一个 edu（主机 03:00.0，线 38，没有别的设备共用）。
  `make test-linux` 加一个场景：实时 VM2 `--pt 0x300`，hypervisor 打出绑定的那一行，VM2 里 `edu_dma.ko`
  （INTx 模式）完成 DMA 并收到 4 次电平中断。既有场景里 e1000e（01:00.0，INTA）的 DM 输出从 `MSI only` 变为绑定。

设计模式：沿用 arch 钩子（`vm_arch_dev_assign` 一类的 Template Method 缝），不另建结构。

## 不做

- 交换芯片（多级桥）；
- RK3588 的 INTx 路由（依赖 HV-292）；
- 静态配置里的根端口后设备的 INTx：静态 VM 的线仍由 `pt_spi` 列出；
- 一条线被多个 VM 的设备共用：`irq_owner` 先到先得，后来的绑定失败。

## 验收与时间盒

- host-test：
  - 线号公式，包括 bus 0、端口后、pin B；
  - 拒绝情况：不是目标的、没有 pin、VF、参数不对；
  - deassign 释放线；
  - INTx Disable 只对没绑线的功能强制。
- `make test`、`make test-linux`（含新场景）、x86 SVM/VMX、RK3588 构建都要通过。
- 时间盒 1 天。

## 关卡② 修订

- **major**：`ptdev_target` 先按“线号 < 1024”检查 a2，带 PCI flag 时 bus 4 及以上的 BDF 被拒。改为：带 flag 时上限 0x10000。
- **minor**：Service VM 释放线之后 `intx` 仍为真。改为在写命令寄存器时查当前绑定（D3）。
- **minor**：ARI 功能的线算错。改为返回 ENODEV（D2）。
- **minor**：DM 对其他拒绝直接中止启动。改为退回 MSI only（D4）。
- **minor**：与静态 VM 的 bus-0 功能共用一条线时看不到对方。只在 `pt_pci_dev_intx` 记了 `shortcut:` 注释。
- **nit**：`intx` 存线号，不存 bool；x86 函数挪到它的注释下面。
