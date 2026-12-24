# 切片报告：SR-IOV 第 3 片，VF 转交给别的 VM（ARM）

> 2026-12-10。路线图 HV-065（Jira HV-290）。spec：[2026-12-10-arm-sriov-vf.md](../superpowers/specs/2026-12-10-arm-sriov-vf.md) D3 与“第 3 片”（本片按实现修订）。

## 做了什么

- `pci_vdev.c`：
  - `pci_vf_lend` 把一个开着、没借出的 VF 借给别的 VM，或者还回来，在 vdev 锁下完成；借出时读 VF 的能力（`pci_scan_caps`）。
  - 借出的 VF 在目标 VM 里：ID 与 BAR 取自记录（VF 自己读 FFFFh / 0）；能否解码看 PF 的 VF MSE。
  - 持有者视图里借出的 VF 读全 1；PF 的 FLR 位在借出期间被丢弃。
- `pci.c`：
  - 借出期间，`pci_sriov_ctl` 让 VF Enable 与 VF MSE 保持硬件值。
  - 这期间持有者清掉的 VF Enable 记为 `off_due`，最后一个 VF 还回时补做。
  - `scan_caps` 导出为 `pci_scan_caps`。
- `pt_pci.c`：
  - `pt_pci_dev_assign` 接受 VF：不借给 PF 持有者自己，先借再 `take()`，失败则还。
  - deassign 时还 VF；目标 VM 销毁时，`pt_pci_vm_release` 依次静默 VF、解除 SMMU、去掉陷入，再还 VF。
  - 静态配置里写 VF 仍然拒绝（`PCI_PT_EVF`）。
- 板级与设备树：
  - `linux_smmu` 构建里 VM1 静态持有 igb PF（`BOARD_LINUX2_PT`，主机 02:00.0）。
  - `LINUX_QEMU_ARGS` 加根端口 00:05.0 和 igb。
  - VM1 的设备树加 PCI 与 vITS 节点：DTS 按 `CONFIG_ARM_SMMUV3` 选，Makefile 把 `-DCONFIG_*` 传给 DTS 的 cpp。

## 验证

| 项 | 结果 |
|---|---|
| host-test | `pt_pci` 326 条断言。新增 `test_vf_lend`：<br>• VF 关着时不借，不借给 PF 持有者；<br>• 借出后两边的视图，ID、BAR、sizing 取自记录，能力已读；<br>• 不能借两次；<br>• VF MSE 没开时不借；<br>• 持有者关 VFE、发 FLR / AF FLR、置 D3hot、被静默，都拿不走 VF；关后再开会取消补关；<br>• 用更少的 NumVFs 重开后，旧记录不借；<br>• deassign 后补关 VF，销毁时归还；<br>• SMMU 拒绝时撤销借出；<br>• 静态配置拒绝 VF。<br>19 处针对性变异全部被测试抓到。`pci_vdev` 125 条不变 |
| QEMU 手工 | 证据在 `hv-artifacts/sriov/evidence-vfh.txt`，见下 |
| 门禁 | `gates.sh`（head f9d54831 加本片改动）：host-test、`make test`（45 场景；`pause_confirmation` 的故障注入轮按设计报 FAIL）、`make test-linux`（含 VM1 重启、看门狗复位）、x86 SVM、x86 VMX、RK3588 构建，全部 rc=0 |

QEMU 手工实测用 `linux_smmu` 构建。另建的 6.12.103 内核（门禁配置加 `PCI_IOV`、`IGB`、`IGBVF`）同时作 VM0/VM1 的 Image 和 `vm2/Image`；initramfs 由当前门禁 pin 60e30648 换掉 `vm2/Image` 而来。门禁镜像没动。过程：

1. VM1 里 igb 绑定 00:05.0，`sriov_totalvfs` 为 7；`echo 2 > sriov_numvfs` 后出现 `00:15.0`、`00:15.2`。
2. VM0 执行 `hyper-dm --vmid 2 ... --rtvm --pt 0x280`。hypervisor 打印 `PCI 2:10.0 8086:10ca -> VM2`、`seen by VM2 at 0:5.0`。
3. VM2 里：
   - 只有 00:05.0 `[8086:10ca]`，BAR0 0x10344000、BAR3 0x10364000（64-bit pref），驱动是 igbvf。
   - igbvf 经邮箱与 VM1 的 igb 通信（VM1 打出 `VF 0 attempted to set invalid MAC filter`）。
   - `eth0` 为 `LOWER_UP`、carrier 1。
   - MSI-X 经 vITS 送达：rx-0 计数 16，VM1 端 PF 链路翻转后为 18，VM2 相应打出 `Link is Down` / `Link is Up`。
4. 借出期间：
   - VM1 读 `00:15.0` 的配置为全 1。
   - VM1 `echo 0 > sriov_numvfs` 时 Linux 报 `IOV Disabled`，但 VM2 的 `eth0` 仍在、仍收中断。
5. `/hsm_test 0 vmop pause 2; ... destroy 2`：打印 `VM2: PCI 2:10.0 quiesced`、`SMMUv3: StreamID 0x280 detached, aborted again`。
   - VF 还回后，VM1 借出期间要求的关闭被补做：`00:15.0` 消失。
   - VM1 再 `echo 1` 得到一个干净的 VF（命令寄存器 0）。

## 关卡②

独立只读审查（R3 隔离 + R2 并发），结论 changes requested，已全部处理：

| 级别 | 问题 | 处理 |
|---|---|---|
| major | 借出期间持有者可经 PMCSR D3hot→D0 或 AF FLR 复位 PF，拿走 VF | 借出期间 PowerState 保持硬件值、AF FLR 位丢弃；host 测试与变异覆盖 |
| minor | 借出不要求 VF MSE | 借出条件加 VF MSE |
| minor | 查记录与借出之间持有者关开 VF，记录变成别的 RID | 借出后核对 BDF，不符则撤回、EBUSY（并发路径，host 测试不覆盖） |
| minor | 功能号非 0 的 VF 在 Linux 里看不到 | `shortcut:` 注释 + spec 记录 |
| minor | 测试缺 `off_due` 清除、旧记录拒绝 | 补测试与变异 |
| nit | `lent` 锁外读、VF 写命令寄存器时 restore_bars、spec 措辞、Makefile 池注释 | 改为原子访问、VF 跳过、措辞与注释已更新 |

修复后重跑了 host-test、变异、全部门禁和 QEMU 手工实测（`evidence-vfh-2.txt`）。

## 已知缺口

- 门禁没有 SR-IOV 场景：门禁内核要加 `PCI_IOV`/`IGB`/`IGBVF`，并重编全部模块与 initramfs。拆为第 4 片。本片门禁只证明新增的 igb 与 VM1 的 PCI 节点不让既有场景回退。
- 借出期间持有者发的 PF FLR / AF FLR 被丢弃、D3hot 被拒（PF 留在 D0），事后不重放。
- ~~功能号非 0 的 VF（igb 的 VF1 在 00:05.2）在目标 Linux 里看不到，同槽两个 VF 不能给同一 VM（`shortcut:`）。~~ 已由 arm64 SR-IOV 第 5 片修复（[spec](../superpowers/specs/2026-12-10-arm-sriov-vf.md)）；2026-12-24 起 x86 也一样，DM 也接受两个 `--pt`（[报告](2026-12-24-x86-two-vfs.md)）。
- 借出期间 NumVFs 不能改（VF 开着时本来就不能改）。
- 只有前 64 个 VF 能借出（`shortcut:`）。
- 借出时读 VF 能力，默认已过 VF Enable 后的 100 ms（`shortcut:`）。
- 只在 QEMU 上验证；RK3588 的 PCIe SR-IOV 直通依赖 HV-292（SMMU-600）。
