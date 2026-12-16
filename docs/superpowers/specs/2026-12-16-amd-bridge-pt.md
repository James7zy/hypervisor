# AMD：根端口后面的设备直通（AMD-Vi）

日期：2026-12-16｜Jira：HV-276（AMD 列，roadmap HV-064）｜时间盒：一个工作段

## 为什么

HV-276 的 ARM 列已经做完（根端口、交换芯片、INTx、SR-IOV 拆到 HV-290），剩下 AMD 和 Intel 两列。按优先级先做 AMD。

真机上的 PCIe 设备一般挂在 root port 后面，这是 x86 真机直通（HV-275）的前提。

## 做（候选，RED 审计后定）

1. **审计 x86 这一侧现在怎么做直通**：
    - 物理枚举走桥（通用的 pci.c 在 ARM 片里已经会走桥）在 x86 上是否生效；
    - `pt_one` 上游检查；
    - x86 的 vBDF：设备在 VM 里出现在 00:槽位.功能；
    - AMD-Vi 的 DTE 按完整 BDF 建表；DTE 表大小，以及 IVRS 设备范围；
    - MSI/MSI-X 重映射（AMD-Vi 中断重映射表）用的是请求者 ID；
    - INTx：桥后设备是走 MSI only，还是像 ARM 那样逐级 swizzle。
2. **最小目标**：x86 实时 VM2 直通挂在 `pcie-root-port` 后面的 edu（或 e1000e），在 AMD（svm）上：
    - DMA 正常；
    - 越界 DMA 被 AMD-Vi 挡住；
    - MSI 到达。
3. **门禁**：x86 DM 门禁（或 x86 Linux 门禁）的 QEMU 命令行加一个 root port 和一个挂在它后面的设备，并给出对应的检查。

## 不做

- ~~Intel VT-d 多跳路径：下一片做；~~ 已解决，见 [VT-d spec](2026-12-16-vtd-bridge-pt.md)；
- 交换芯片：x86 上先只做根端口；
- 热插拔、ATS/PRI；
- SR-IOV：HV-290。

## 验收

1. AMD 桥后直通的 QEMU 场景连续跑 3 次都通过。
2. x86 全部门禁不回退，Intel 现有场景也不回退。
3. 全量关卡②。

## RED 之后补定
- **审计结论**：
    - 枚举已经可用：x86 走的是同一套 `pci_scan`，由 SeaBIOS 给总线编号、开窗口。
    - AMD-Vi 不用改：DTE 覆盖全部 65536 个请求者 ID，每个设备一张中断表；PCIe root port 不产生别名。
- **三处阻断，本片都修**：
    1. x86 的 `pt_one` 不做上游检查，改为调用公共的 `pci_pt_upstream_ok`；不合格时返回 ETOPO。
    2. VM 看到的 BDF：新增公共的 `pci_pt_vbdf()`，arm64 的 `guest_bdf` 改为调用它，属于纯搬移。
        - x86 按 vBDF 呈现设备：函数显示在它上方桥的槽位上，例如 1:0.0 显示为 0:8.0。
        - `cfg_port` 按 vBDF 匹配。
        - `vm_arch_msi_bind` 把 vBDF 换回 host BDF 再去建 AMD-Vi 的 IRTE，结果记在 `msi_host[k]`。
        - 已被别的槽位占用的 vBDF 拒绝分配。
    3. DM：x86 的 `guest_pt_intx` 对 bus ≠ 0 返回 -ENOENT，launch 于是走"询问 hypervisor，被拒就只用 MSI"的路径。
- **INTx**：fail-closed，只用 MSI。IOAPIC 的 swizzle 留到以后。
- **shortcut**：root port 的 Bus Master 由固件设置，hypervisor 不去打开它。真机上要处理。
- **门禁**：
    - `PT_MACHINE` 加上 rp8（0:8.0）和挂在它后面的 edu（1:0.0）；
    - 新增只在 svm 上跑的实时 VM2 一轮：`--pt 0x100`；
    - 检查：VM2 在 00:08.0 看到这个 edu，GPA = HPA，DMA 正常，0x41000000 被挡，4 次 MSI 到达，INTx 被拒后只用 MSI，最后被 quiesce。
- **RED** 是 ee7a864a。DM 换成 7e1f3df5，x86 initramfs 只换 bin/hyper-dm，备份为 `*.pre-bridgedm`。
- **arm64 hypervisor 二进制会变**（guest_bdf 搬移），所以 arm64 的直通门禁（make test、test-linux）必须跑。

## 结果

- RED 提交 `ee7a864a`。第 1 轮 feat `7b5d1717`、test `d88f7c68`：
    - 审查 FAIL，1 个 major：交换机后面的功能不做 ACS 分组就被接受。改为要求功能自己单独成组（`pci_pt_group` 的 lo == hi），否则 `ETOPO`；交换机后面的功能拒绝，不按组分配（shortcut）。
    - 门禁 `test-x86-dm`（svm）失败：root port 后面 edu 的 DMA 是 BAD、MSI 正常。根因在 QEMU 9.2.4 的 amd-iommu（过时的总线号），修复成为 gate QEMU 的第三个补丁，见[调试记录](../../debug/2026-12-16-qemu-amdvi-stale-bus-num.md)。同一个 `d88f7c68` 只换 QEMU 就通过。
- 按审查补的：`vm_x86_pt_test`（host 编 `vm_x86.c`）、看门狗槽位拒绝、`pci_pt_vbdf` 的可见性限制写进文档。第 2 轮审查 PASS，另指出 x86 记不到 ACS（没有 ECAM），所以今天任何交换机后面的功能都会被拒绝。
- 最终 feat `0c232947`、test `05ee8ae5`：验收 6/6（`test-x86-dm` svm ×3、vmx，`test-x86-linux` svm、vmx），关卡② 8/8，见[报告](../../reports/2026-12-16-amd-bridge-pt.md)。
- 镜像：x86 initramfs `81055bc7` → `c0296961`，只换外层与 VM2 那层的 `bin/hyper-dm`（`bac03bea` → `7e1f3df5`）。
