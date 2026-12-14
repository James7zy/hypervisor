# Service VM 的 USB 主控制器：切片报告

> 日期：2026-12-14。HV-66（DM-018）第 5 片的前半（5a）。后半（5b）是 DM 用 usbdevfs 把 USB 设备直通给 VM2，本片为它准备 Service VM 一侧的 USB 设备。

## 背景

- 第 5 片要把 Service VM 上的 USB 设备交给 VM2。
- 探测发现，QEMU 上的 Service VM 原本没有 PCI 总线：
    - 物理 PCI 功能都由 hypervisor 按 `pt_bdf` 分给 VM（VM1 的 igb），或由 DM 运行期 assign 给 VM2；
    - Service VM 的设备树没有 pcie 节点。
- 所以 Service VM 没有 USB 主控制器，也就没有可直通的 USB 设备。

## 改了什么

| commit | 内容 |
|---|---|
| `6529f35a` | `board.h` 新增 `BOARD_SERVICE_PT`（`pt_bdf = { 0x800 }`），`vm_configs[0]` 用它。`qemu_virt.dts` 的 pcie 节点、`linux,pci-probe-only` 和 vITS 节点从只给 VM1 改为 VM0、VM1 都有（仍限 `CONFIG_ARM_SMMUV3`）。`LINUX_QEMU_ARGS` 加 Root Port 00:0d.0、qemu-xhci 和 usb-kbd。SMMU 表池 80 → 88 页。 |
| `bbfc7ac1` | Service VM 的 initramfs 加 `usb-common`、`nls_base`、`usbcore`、`xhci-hcd`、`xhci-pci`（`979d9fd2` → `7c63b927`，本机和 D 都已换，备份 `*.pre-usbpt`）。Linux gate 新增 Service VM 的 USB 检查；原来"Service VM 没有 PCI"的断言改为"Service VM 的 PCI 只有它自己的 00:0d.0"。 |

## 设计要点

- **复用静态 `pt_bdf`**：与 VM1 拿 igb 是同一条路径（`pt_pci_vm_assign`：`iommu_assign`、BAR GPA = HPA、ECAM 陷入）。hypervisor 不需要改代码，只加配置。
    - VM0 不会成为 assign / deassign 的目标（`hypercall.c` 拒绝 `target == caller`），也不会被 teardown，所以运行期 assign 的窗口收回逻辑不会作用到它。
    - `configured()` 会拒绝把 08:00.0 再 assign 给 VM2（EBUSY）。
- **总线号**：hypervisor 深度优先编号，Root Port 按槽位顺序 4、5、7、9、0xd 依次得到总线 1、2、3、4（交换机占 5–7）、8，所以 qemu-xhci 在 08:00.0。Service VM 在总线 0 的 00:0d.0 看到它。
- **INTx 线**：Root Port 放在槽 0xd，Pin A 走 INTID 36。这条线只有 VM1 的 igb 用，而 igb 只用 MSI-X；没有放在 0xa，因为 0xa 和借给 VM2 的 edu 共用 INTID 37。xhci 本身走 MSI-X（vITS）。
- **SMMU 表池**：Service VM 的 domain 是它整个 768 MB RAM（2 MB 块，约 4 页），StreamID 0x800 另占一个 stream table L2 页。VM2 退化到 4 KB 页时，最坏共 83 页，所以把池加到 88 页。

## 已接受的差异

- 只有 QEMU 的 `linux_smmu` 构建有这个配置。RK3588 上 Service VM 的 USB 是平台设备，不走这条路径。
- `linux_smmu` 构建离不开这台 qemu-xhci：QEMU 不带它时，VM0 起不来。用这个构建的只有 test-linux 和 test-soak，两者都用 `LINUX_QEMU_ARGS`。

## 验证

- **Linux gate**：
    - Service VM 的 `xhci_hcd` 绑定 00:0d.0，用 1 个 MSI-X 向量；
    - `1-1` 是 QEMU USB Keyboard（0627:0001，480 Mbit/s），节点为 `/dev/bus/usb/001/002`；
    - Service VM 的 PCI 设备只有 `0000:00:0d.0`，设备树里有 1 个 pcie 节点，借给 VM2 的 edu 看不到。
- **独立审查：FAIL，已全部修复。**
    - 阻断项：后面一条旧断言仍要求 Service VM 没有 PCI。已改为上面的断言。
    - 其余问题：SMMU 池的最坏情况（加到 88 页）；INTx 与借出的 edu 共线（Root Port 改放 0xd）；feat 提交单独不能启动（把 QEMU 参数并进 feat）；断言写法。
- **门禁**：
    - host-test、test、svm、vmx、rk3588 build：@`a057b6fd` 全部 rc=0；
    - test-linux：@`bbfc7ac1` 通过。两个提交之间只改了 gate 脚本：`ls` 的彩色输出改成 `echo *`。
