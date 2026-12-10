# ARM SR-IOV 第 4 片：门禁里的 VF 转交（2026-12-10）

HV-065（Jira HV-290）的第 4 片，Jira HV-293。spec：[2026-12-10-arm-sriov-vf.md](../superpowers/specs/2026-12-10-arm-sriov-vf.md) 的“第 4 片”。

## 做了什么

- 门禁内核加 `PCI_IOV`，igb / igbvf 编成模块，全部 40 个模块对着新树重编，重打 initramfs（做法见
  [门禁重建](../devlog/2026-11-06-linux-gate-rebuild.md) 的 2026-12-10 修订）。`tests/linux-gate.sha256` 两行都换了，
  `guest/linux-6.12-qemu_virt.config` 同步。
- `make test-linux` 在 e1000e MSI-X 场景之后加 SR-IOV 场景，把第 3 片的手工实测固定下来：
  1. VM1 载入 igb，拉起 PF 链路，开 2 个 VF，VF 0 读到 `8086:10ca`。
  2. DM 以 `--rtvm --pt 0x280` 起 VM2：hypervisor 打出 `PCI 2:10.0 8086:10ca -> VM2`、`seen by VM2 at 0:5.0`；DM 退出，VM2 留着。
  3. VM2 载入 igbvf，链路 up（经 PF 的邮箱），3 个 MSI-X 向量在 vITS 上且有投递（igbvf 的 watchdog 每 2 s 触发一次 rx 向量）。
  4. VM1 读 VF 0 为全 1；关 `sriov_numvfs` 后 SR-IOV Control 仍是 VFE|VF MSE，VM2 读 VF 配置 0x08 仍是 `02000001`（硬件的类代码，VF 关了会读全 1）。链路不再恢复：VM1 的 igb 关了 VF 后不再应答 VF 邮箱（igbvf 报 `PF still resetting`），这是 PF 驱动的行为，不作断言。
  5. VM2 关机、销毁：`VM2: PCI 2:10.0 quiesced`、`StreamID 0x280 detached, aborted again`；VM1 读 SR-IOV Control 的 VFE、VF MSE 已清（补做的关闭）。

## 验证

| 项 | 结果 |
|---|---|
| 换装 | 旧钉住值备份为 `Image.pre-sriov`（b0ddd04b）与 `initramfs-pre-sriov.cpio.gz`（60e30648）；新 Image 1808d373、initramfs 684bd366，`sha256sum -c` 通过 |
| 门禁 | 换装后用默认路径跑 `gates.sh`：host-test、`make test`（`pause_confirmation` 的故障注入轮按设计报 FAIL）、`make test-linux`（SR-IOV 场景 14 s）、x86 SVM、x86 VMX、RK3588 构建，全部 rc=0 |

## 关卡②

独立只读审查（R1：只改测试、门禁内核配置和钉住镜像），结论为批准，没有 major。几条意见都已处理：

- **minor**：`bound=igbvf` 证明不了 VF 还开着（Linux 不会热拔）。改为在 VM2 里读 VF 配置 0x08，hypervisor 对它读的是硬件。
- **minor**：MSI-X 原先只数了向量的个数。改为链路 up 后等 3 s，断言 3 个向量的计数之和大于 0。
- **minor**：钉住的镜像要先换装、再用默认路径跑门禁。已按换装流程完成，见上表。
- **nit**：断言失败时打出原始输出；spec 补上了 `NET_VENDOR_*` 这些只是菜单的连带项。

审查同时逐字节核对了镜像：

- 新 initramfs 只比旧的多 3 个模块，并换了 `vm2/Image`，其余文件全部一致；
- 40 个模块的 vermagic 一致；
- 配置文件与构建树的 `.config` 相同；
- QEMU igb 的 SR-IOV 能力在 0x160。

开发过程中门禁跑了 6 轮。前 5 轮暴露的都是场景脚本本身的问题，hypervisor 代码没有问题：

- `od` 输出带前导空格；
- VM1 关 VF 后 igb 不再应答 VF 邮箱，VF 链路回不来；
- 场景结束时控制台焦点留在 VM1。

## 已知缺口

- RK3588 板上暂存的 Image / initramfs 仍是旧钉住值，下次上板时按新 sha256 重新暂存（板上没有 igb，不影响板上场景）。
- 真机 SR-IOV 依赖 HV-292（SMMU-600）。
