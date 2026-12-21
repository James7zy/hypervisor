# AMD：直通 PCIe root port 后面的功能（AMD-Vi）：切片报告

> 日期：2026-12-16。x86（AMD，QEMU）的桥后直通。设计见 [spec](../superpowers/specs/2026-12-16-amd-bridge-pt.md)；arm64 的对应工作见 [ADR-0043](../adr/0043-arch-iommu-dma-isolation.md) 的 2026-12-10 修订。门禁顺带发现一个 QEMU 缺陷，见[调试记录](../debug/2026-12-16-qemu-amdvi-stale-bus-num.md)。

## 为什么要做

- x86 只直通过总线 0 上的功能。真机上的网卡、NVMe 大多在 root port 或交换机后面。
- RED 审计：
    - **枚举已经可用**：x86 走同一套 `pci_scan(false)`，SeaBIOS 给总线编号、开窗口。
    - **AMD-Vi 不用改**：DTE 覆盖全部 65536 个 DeviceID，每个设备一张中断表；PCIe root port 不产生别名。
    - **三处阻断**：x86 的 `pt_one` 不做上游检查；x86 让 VM 看到主机 BDF，而 VM 只扫描总线 0；DM 对 bus ≠ 0 的 INTx 回 -EINVAL。

## 改了什么

| commit | 内容 |
|---|---|
| `0c232947` | 通用：`pci_pt_vbdf()`（arm64 的 `guest_bdf` 改为调用它，纯搬移）。x86：`pt_one` 加 `pci_pt_upstream_ok` 与隔离组检查；`vm_x86.c` 按 vBDF 呈现、按主机 BDF 绑 MSI。DM：bus ≠ 0 的 `guest_pt_intx` 回 -ENOENT。x86 gate initramfs 重新 pin。10 个文件，+93/-22。 |
| `05ee8ae5` | host 测试：`x86_pci_test` 加 `test_topology`、`test_vbdf`、`test_switch`；新 `vm_x86_pt_test`；`dm_x86_load_test` 加 -ENOENT。门禁：`PT_MACHINE` 加 root port 与 edu，`test-x86-dm` 加只在 svm 上跑的桥后一轮。6 个文件，+341/-8。 |

### 设计

- **vBDF**：`pci_pt_vbdf()` 把功能放在总线 0 上：在根总线上的就是自己的槽位，否则用正上方那个桥（root port 或交换机下行端口）的槽位，功能号不变。1:0.0 在 root port 0:8.0 后面，VM 看到的是 0:8.0。VM 不需要桥就能找到它；它的 DMA 和 MSI 仍用主机 BDF。
    - **可见性限制**（审查 minor）：单独一个非 0 号功能会被 Linux 的扫描跳过（槽位的 0 号功能不存在）；多功能的 root port 下面的功能都映射到槽位的 .0，所以每个 VM 只能拿其中一个。
- **x86 `pt_one`**：先 `pci_pt_upstream_ok`，再要求 `pci_pt_group` 的 lo == hi（自己单独成组），否则 `ETOPO`。
    - **交换机一律拒绝**（第 1 轮审查的 major）：没有 ACS 的交换机下，同组的兄弟可以点对点 DMA，绕过 AMD-Vi。arm64 按组整体分配（`iommu_assign_group`）；x86 这里直接拒绝（shortcut，等 x86 板子真把设备放在交换机后面时再做组分配）。
    - **x86 今天记不到 ACS**（第 2 轮审查；ECAM 之后已解决，见 [ECAM 报告](2026-12-16-x86-ecam.md)）：`pci_scan(false)` 不读扩展能力，CF8 也够不到扩展配置空间，所以任何交换机后面的功能今天都会被拒绝。要支持带 ACS 的交换机，先要有 ECAM。
- **`vm_x86.c`**：
    - 每次分配记一个 vBDF；与已分配的 vBDF 冲突时拒绝，VM 有 vwdt 时 i6300ESB 的槽位也拒绝；
    - `cfg_port` 按 vBDF 匹配；
    - `vm_arch_msi_bind` 把 vBDF 换回主机 BDF 再建 AMD-Vi 的 IRTE，记在 `msi_host[k]`；unbind 按 `msi_host` 清 IRTE。
- **INTx：只用 MSI**：DM 的 `guest_pt_intx` 对 bus ≠ 0 回 -ENOENT，launch 于是走“问 hypervisor，被拒就只用 MSI”的路径（x86 回 EINVAL）；`pci_vdev` 强制置 INTx Disable。IOAPIC 的 swizzle 留到以后。
- **shortcut**：root port 的 Bus Master 由固件设置，hypervisor 不去打开它（QEMU 的 DMA 不看桥的这一位）；真机固件若没开，要补上。

```mermaid
sequenceDiagram
    participant G as 实时 VM2 Linux
    participant HV as hypervisor vm_x86.c cfg_port
    participant P as pci_vdev / 主机配置空间（1:0.0）
    participant IV as AMD-Vi
    participant D as edu（主机 1:0.0）
    G->>HV: CF8/CFC 访问 0:8.0（vBDF）
    HV->>HV: 按 vBDF 找到这次分配
    HV->>P: 转成主机 1:0.0 的配置访问（INTx Disable 强制置位）
    P-->>G: 读到 edu 的配置空间
    G->>HV: 写 MSI 地址/数据（vBDF 0:8.0）
    HV->>HV: vm_arch_msi_bind：vBDF → 主机 BDF 1:0.0，记 msi_host[k]
    HV->>IV: 按 DeviceID 0x0100 写 IRTE
    D->>IV: DMA 与 MSI，请求者 ID 0x0100
    IV-->>G: DMA 落进 VM2 的 RAM；MSI 经 IRTE 重映射送达
```

### 设计模式

- 不新增结构：复用通用层已有的 `pci_pt_upstream_ok`、`pci_pt_group`（arm64 已在用），把 arm64 的 `guest_bdf` 提成通用的 `pci_pt_vbdf()` 两边共用。

## 验证

- **host 测试**：`x86_pci` 46 → 57 条断言（`test_switch` 用 `--wrap=pci_cfg_read` 造出交换机拓扑）；新 `vm_x86_pt` 12 条（在 host 上编 `vm_x86.c`，检查 vBDF 冲突、看门狗槽位、`cfg_port`、按主机 BDF 的 MSI bind / unbind）；`dm_x86_load` 53 → 54。
- **RED**：RED 提交 `ee7a864a`。
- **门禁第 1 轮**（feat `7b5d1717`、test `d88f7c68`，日志在 gate 日志目录的 `r1/`）：`test-x86-dm`（svm）失败，root port 后面的 edu 往自己 RAM 的 DMA 是 BAD，MSI 却正常：

```
edu_dma: 0000:00:08.0 irq 27
edu_dma: own RAM copy BAD
edu_dma: outside 0x41000000 READ ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff
edu_dma: 4 interrupts
```

  根因在 QEMU 9.2.4 的 amd-iommu：建地址空间时记下了过时的总线号 0，1:0.0 的 DMA 按 DeviceID 0x0000 翻译，被 hypervisor 挡住（fail-safe）。修复成为 gate QEMU 的第三个补丁，见[调试记录](../debug/2026-12-16-qemu-amdvi-stale-bus-num.md)。同一个 `d88f7c68` 只换 QEMU 二进制就通过（`amdvi-check/`）：

```
head d88f7c68 make test-x86-dm (svm) rc=0 time=213s [slot 0]
```

- **验收**（第 2 轮，D 的新 QEMU，候选 `05ee8ae5`）：

```
head 05ee8ae5 make test-x86-dm (svm) #1 rc=0 time=193s [D-ok on-D-s0]
head 05ee8ae5 make test-x86-dm (svm) #2 rc=0 time=198s [D-ok on-D-s0]
head 05ee8ae5 make test-x86-dm (svm) #3 rc=0 time=193s [D-ok on-D-s0]
head 05ee8ae5 make X86=vmx test-x86-dm rc=0 time=95s [D-ok on-D-s0]
head 05ee8ae5 make test-x86-linux (svm) rc=0 time=272s [D-ok on-D-s0]
head 05ee8ae5 make X86=vmx test-x86-linux rc=0 time=113s [D-ok on-D-s0]
```

  svm 三次的 root port 一轮都是（#2 的 `/init` 是 9 s）：

```
behind a root port: real-time VM2 --pt 0x100 (edu at 1:0.0, port 0:8.0), /init in 8 s; seen at 0:8.0 (lspci), BAR0 0xfe600000 (GPA = HPA); DMA through its RAM ok, 0x41000000 blocked, 4 MSIs remapped through its AMD-Vi interrupt table; INTx refused, MSI only; quiesced at the destroy
```

  - vmx 按设计跳过这一轮（VT-d 后面的 root port 留给下一片，已在 [VT-d 报告](2026-12-16-vtd-bridge-pt.md) 补上）。
  - `test-x86-linux` 的计数与上一片相同：svm `io_req 2323 / hsm 2462`，vmx `2307 / 2446`。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/x86bridge/`（`sum`、各项 `*.log`；验收在 `adm-*.log`、`xlin-*.log`；第 1 轮在 `r1/`，QEMU 单独验证在 `amdvi-check/`）。候选 `05ee8ae5`，8 项全部 rc=0：

```
head 05ee8ae5 make test-linux rc=0 time=348s [D-ok on-D-s0]
head 05ee8ae5 make host-test rc=0 time=8s [local NOT-ON-D]
head 05ee8ae5 make test rc=0 time=804s [D-ok on-D-s0]
head 05ee8ae5 make test-x86 (svm) rc=0 time=111s [D-ok on-D-s0]
head 05ee8ae5 make X86=vmx test-x86 rc=0 time=113s [D-ok on-D-s0]
head 05ee8ae5 rk3588 build rc=0 time=5s [local NOT-ON-D]
head 05ee8ae5 make test-x86-dm (svm) rc=0 time=196s [D-ok on-D-s0]
head 05ee8ae5 make X86=vmx test-x86-dm rc=0 time=82s [D-ok on-D-s0]
```

- arm64 的 `guest_bdf` 改为调用通用的 `pci_pt_vbdf()`，所以 arm64 的 `make test`（结尾 `ALL PASS`）与 `test-linux` 也算这一片的证据。
- 关卡② 里的 `test-x86-dm`（svm）root port 一轮同样通过。

### gate 镜像

| 镜像 | 之前 | 之后 | 变化 |
|---|---|---|---|
| x86 gate initramfs | `81055bc7…` | `c0296961…` | 外层与 VM2 那层的 `bin/hyper-dm`（`bac03bea` → `7e1f3df5`） |

- 旧版留作 `*.pre-bridgedm`。bzImage 不变，arm64 镜像不变。

## 独立审查

- **第 1 轮 FAIL**，1 个 major：交换机后面的功能不做 ACS 分组就被接受；没有 ACS 的交换机下，兄弟功能的点对点 DMA 会绕过 AMD-Vi。已修：要求自己单独成组，否则拒绝。
    - minor：`vm_x86.c` 没有测试 → 新增 `vm_x86_pt_test`；
    - minor：看门狗的槽位可能被 vBDF 占用 → 拒绝；
    - minor：`pci_pt_vbdf` 的可见性限制 → 写进文档（见“设计”）；
    - minor：VT-d 下的 root port 没有测试 → 下一片（已做，见 [VT-d 报告](2026-12-16-vtd-bridge-pt.md)）；
    - 另有几个 nit。
- **第 2 轮 PASS**：对 `vm_x86.c` 的变异抓到 7 / 9。存活的 2 个在静态路径（`x86_vm_pt_assign`）上，今天静态直通表都在总线 0，无害，接受为缺口。另指出 x86 记不到 ACS（见“设计”）。

## 墙钟

- 14:32 上一片文档提交 `db16aa8d` 之后开始：14:41 RED 提交（`ee7a864a`）；14:44 第 1 轮（`7b5d1717` / `d88f7c68`），14:50 门禁失败；定位 QEMU 并打补丁，14:59 本机 QEMU 换好，15:03 单独验证通过；15:00–15:01 第 2 轮（`0c232947` / `05ee8ae5`）；验收日志写到 15:22，关卡② 的 `sum` 15:50 写完；之后是本文档。

## 已知缺口

- **交换机后面的功能一律拒绝**：~~x86 记不到 ACS（没有 ECAM，CF8 够不到扩展能力）~~ 已解决，见 [ECAM 报告](2026-12-16-x86-ecam.md)：每个下行端口都有 ACS 时可以直通。仍不做组分配。
- **只用 MSI**：桥后功能的 INTx（IOAPIC swizzle）没有做。
- **root port 的 Bus Master 不由 hypervisor 打开**（shortcut）。
- ~~**VT-d 下的桥后直通没有测试**（下一片）。~~ 已解决，见 [VT-d 报告](2026-12-16-vtd-bridge-pt.md)。
- **静态路径的 2 个存活变异**（`x86_vm_pt_assign`）：静态表今天只有总线 0。
- **vBDF 的可见性限制**：单独的非 0 号功能看不到；多功能 root port 下每个 VM 只能拿一个。
- **gate QEMU 的第三个补丁没有报给上游**，本机 `/usr/local/bin` 的 stock QEMU 仍有这个缺陷（用户决定）。
