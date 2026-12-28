# 切片报告：桥后设备直通/ARM-b（guest BDF 与桥后 MSI）

> 2026-12-09。来源：路线图 HV-064（Jira HV-276，原 Linear H-372）“直通 PCI 拓扑：桥后设备与 SR-IOV VF（三家）”的 ARM 列第二片。
> 设计见 [spec](../superpowers/specs/2026-12-09-hv064-arm-b-guest-bdf-msi.md)，用法见 [devlog](../devlog/2026-12-09-hv064-arm-b-guest-bdf-msi.md)。
> 上一片：[桥后设备直通（通用 + ARM）](2026-12-09-hv064-arm-bridge-pt.md)。

## 选题（架构师裁定）

上一片报告的“下一步”：桥后设备没有 MSI（物理 ITS 只到 DeviceID 255），Linux guest 也枚举不到总线 1 上的设备。
两者都能在 QEMU 上验收，也都是 RK3588 上 NVMe / 网卡直通的前提，所以一片做完：guest BDF（D1）、MSI 名字转换（D2）、
16 位 DeviceID 的物理 ITS（D3）、DM 只用 MSI 启动桥后设备（D4）。

## 提交

| commit | 内容 |
|---|---|
| `5efa5d0` | `[kernel][feat] gic`：Device 表 16 位 DeviceID（按 `GITS_TYPER.Devbits`，最少 8 位，独立 512 KB 槽）、64 张 ITT 的池（`its_itt_pick`，复用前清零）；host 测试 |
| `8b2670c` | `[kernel][feat] pci`：`pci_vdev.vbdf`；Root Port 后的设备在 VM 里出现在 `00:<槽位>.<功能号>`；同一 guest BDF 拒绝；MSI 用 guest BDF、arch 换回主机 BDF；强制 INTx Disable；host 测试、SMMU 场景期望 |
| `124883b` | `[device_virt][feat] dm`：桥后设备 `guest_pt_intx` 返回 `-ENOENT`，DM 只用 MSI 启动；host 测试 |
| `dd5ab91` | `[tests][test] pci`：Linux gate 的 e1000e 挂到 `pcie-root-port` 后，`--pt 0x100`；新 initramfs 的 sha256 |
| 文档提交 | spec、本报告、devlog、`current-architecture.md`、`arch-hook-contract.md` |

## 验证

全部在 head `c139123`（文档提交 squash 前，代码与测试相同）上，逐个串行运行（同一时刻只有一个 QEMU）：

| gate | 结果 |
|---|---|
| `make host-test` | rc=0；`pt_pci PASS (151 assertions)`、`pci_vdev PASS (125)`、`gic_its PASS (61)`、`vmmapi PASS (103)` |
| `make test` | rc=0，46 组 `ALL PASS`（含 `test-qemu-smmu` 桥启动：VM1 在 00:02.0 看到桥后 edu，01:00.0 处读全 1） |
| `make test-linux` | rc=0，`Linux XVM PASS`；新 initramfs（只换 `/hyper-dm`）sha256 `f51b5f64…` |
| `make test-x86`（SVM，修好的 QEMU） | rc=0，11 个场景 PASS |
| `make X86=vmx test-x86`（KVM） | rc=0，11 个场景 PASS |

Linux gate 的关键行：

```
[hv] PCI 1:0.0 8086:10d3 -> VM2
[hv]   seen by VM2 at 0:4.0
dm: vm2 device 0x100 INTx: none, MSI only
HV-061/MSI-X ARM, HV-064/ARM-b: real-time VM2 --pt 0x100 (e1000e behind a root port, seen at 00:04.0), DM exited:
5 MSI-X vectors each on its own (ITS-PCI-MSIX-0000:00:04.0, ...); vector 2 masked: not delivered, PBA 0x4;
unmasked: delivered once, PBA 0x0
```

时间盒：1 个工作日，当天完成，未超。度量：实现中 Linux gate 第一次超时（DM 对总线非 0 的 BDF 返回 `-EINVAL`，
`--pt` 整个启动失败），由此加了 D4；关卡② 第一轮 changes requested，修复后复审 approve；修复后的四个门禁首次即通过。

## 架构师评审（关卡②）

独立评审（只读 subagent，REVIEW.md，风险 R3：物理 ITS 的 Device 表与 ITT 分配改变）。

- 第一轮：**changes requested**。1 条 major：同一槽位的两个 Root Port（多功能设备）或槽位里另有总线 0 的设备时，两个
  功能算出同一个 guest BDF，VM 的 ECAM 与 vITS 会混淆。2 条 minor：guest 清掉 INTx Disable 后主机 Root Port 拉起的线
  可能属于别的 VM；ITT 池的选择逻辑没有测试。
- 处理（架构师裁定）：`take()` 在做任何事之前拒绝同一 VM 里重复的 guest BDF（`VM_DEV_EBUSY`，spec D1）；`pci_vdev`
  对 `vbdf != 主机 BDF` 的功能保持 INTx Disable（spec D4）；ITT 选择抽成纯函数 `its_itt_pick` 并加 host 测试。修复 squash
  进对应提交。
- 复审：**approve**。可选 minor 一条（分配时不主动置 INTx Disable，FLR 会清掉它），不可利用，记入已知缺口。

## 已知缺口

- **x86 列**（AMD-Vi、VT-d 多跳路径、`pt_one` 的上游别名 / ACS 检查、x86 的 vBDF）：HV-064 剩下的部分，未做。
- **桥后设备的 INTx**：不绑定（D4，fail-closed）；以后要 INTx 时由 `HC_DEV_ASSIGN` 回报槽位的线。
- **INTx Disable 只在 guest 写命令寄存器时强制**：分配时不主动置位，FLR 后会被清掉；线若被别的 VM 持有，只会多出
  一次虚假中断，不跨 VM 投递数据。（2026-12-28 补：分配时它已经置位了，扫描和收回都置，见
  [spec](../superpowers/specs/2026-12-28-msix-unfit-table.md)；guest 自己 FLR 之后仍会被清掉，直到它写命令字。）
- **guest 看到的虚拟桥、交换芯片后的设备**：未做（上一片 D4 仍拒绝交换芯片后的设备）。
- **vITS 只有 256 个 DeviceID**：guest BDF 都在总线 0，目前够用；guest 要看到多条总线时需要扩。
- **Root Port 后只有 fn≠0 的设备**：VM 在该槽位看不到 fn 0，Linux 不会探测这个槽位。
- **真机**：RK3588 上 DeviceID 不一定等于 BDF（需要 `msi-map`），`Devbits` 可能超过 16；都未验证。

## Jira 同步

路线图从今天起在 Jira 项目 HV（用户指示）。合入 develop 后在 HV-276 评论两片的提交、门禁结果与报告路径，
状态改为 In Progress（x86 列未做，不关闭）。

## 下一步

HV-064 的 ARM 列在 QEMU 上能验收的部分已做完。下一片是 x86 列：AMD-Vi / VT-d 的桥后直通，`pt_one` 调用
`pci_pt_upstream_ok`，并按 D1 的方式给 x86 一个 guest BDF。
