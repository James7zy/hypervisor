# ARM：根端口后面设备的 INTx 直通（2026-12-10）

HV-064（Jira HV-276）ARM 列剩下的一项。spec：[2026-12-10-hv064-arm-intx-behind-port.md](../superpowers/specs/2026-12-10-hv064-arm-intx-behind-port.md)。

## 做了什么

- **ABI**：`HC_PTDEV_ASSIGN` 加 flag `HC_PTDEV_PCI`（uapi `HV_HSM_PTDEV_PCI`）。a2 是目标持有的 PCI 功能，两条线都由 hypervisor 定；
  功能没有 INTx 时回 ENODEV。按 ADR-0035 的 H-286 先例不升 minor，见 ADR-0035 的 2026-12-10 修订。`hsm.ko` 不改。
- **hypervisor**：
  - 新增 arch 钩子 `vm_arch_dev_intx`。arm64 上它走 `pt_pci_dev_intx`：读 Interrupt Pin，用 vBDF 的槽位（即端口的槽位）按各板的
    `BOARD_PCIE_INTX(s, p)` 算出线，以同号 `ptdev_assign`，再把线号记在 vdev 的 `intx`。
  - 返回 ENODEV 的情况：VF、根端口后面 device 号不为 0 的功能、RK3588（公式为 0）。x86 回 EINVAL。
  - deassign 释放这条线。
  - `pci_vdev` 只在那条线**此刻**仍归这个 VM（`ptdev_bound`）时才不强制 INTx Disable。
- **DM**：根端口后面的功能改用新 flag 绑定。被拒绝（旧 hypervisor、线已归别人）时打出 `refused (...), MSI only`，然后照常启动。
- **门禁**：`LINUX_QEMU_ARGS` 加 `rp7`（00:07.0）和它下面的 edu（主机 03:00.0）。`make test-linux` 加一个场景：实时 VM2 `--pt 0x300`，
  hypervisor 打出 `VM2: PCI 3:0.0 INTx -> line 38`，VM2 里 `edu_dma` 的 DMA 正常，`0x80080000` 被挡，INTID 38 上收到 4 次电平中断。
  e1000e 场景的期望改为绑定在 INTID 35 上。initramfs 只换了 `/hyper-dm`，钉住值第 2 行改为 77ecd67e
  （旧值 684bd366 备份为 `initramfs.pre-intx.cpio.gz`）。

## 验证

| 项 | 结果 |
|---|---|
| host-test | 通过：hypercall 356、pt_pci 344、pci_vdev 128、vmmapi 109、pt_mmio 28 条断言 |
| 门禁 | `gates.sh` 全部 rc=0：host-test、`make test`（`pause_confirmation` 故障注入轮按设计报 FAIL）、`make test-linux`（含新场景）、x86 SVM、x86 VMX、RK3588 构建 |

修复 review 意见之前的版本，`make test-linux` 第一轮就通过了。修复之后又完整跑了一遍 `gates.sh`。

## 关卡②

独立只读审查（R2：改了 ABI 和中断归属）。第一轮结论为 FAIL，有 1 个 major：

- **major**：带新 flag 时 a2 是 BDF，但 `ptdev_target` 仍按线号上限 1024 检查，bus 4 及以上的功能被拒。现在 DM 被拒后会中止启动，
  所以这类设备会从“能用 MSI”退化成“起不来”。

修复与 4 个 minor 的处理见 spec 的“关卡② 修订”。复审结论为 PASS。复审提出的剩余缺口：Service VM 在 guest 运行中释放线后，
INTx Disable 要等 guest 下一次写命令寄存器才会重新强制。已在 `pci_vdev.c` 用 `shortcut:` 记下。

## 已知缺口

- 与静态 VM 的 bus-0 功能共用一条线时，hypervisor 看不出冲突（`pt_pci.c` 的 `shortcut:`）；
- RK3588 的 INTx 路由归 HV-292；
- 交换芯片（多级桥）是 HV-064 ARM 列的下一项。
