# x86：VT-d 下的 SR-IOV 驱动轮（SR-IOV VF 直通 Intel 列）：切片报告

> 日期：2026-12-21。关联：HV-065（Jira HV-290）的 Intel 列。AMD 列的最后一片见 [SR-IOV 门禁报告](2026-12-21-x86-sriov-gate.md)；设计见 [spec](../superpowers/specs/2026-12-16-amd-sriov-vf.md) 的“Intel 列：VT-d 下的驱动轮”。至此 HV-065 的 ARM、AMD、Intel 三列全部完成。

## 为什么要做

- AMD 列的 `sriov_round`（真实 igb / igbvf 驱动）只在 svm 上跑，vmx 打印 `svm only`。
- ECAM、VF BAR 放置、PF 持有、VF 借出这些机制都在 `arch/x86/common` 与通用代码里，VT-d 与 AMD-Vi 共用。差别只在 IOMMU：
    - VT-d 下，DMA 经上下文表项（按主机 BDF）；
    - MSI-X 经按源 ID 校验的 IRTE。
- 这一片让驱动轮在 VT-d 上也跑一遍，并让两个后端都断言驱动轮期间 IOMMU 没有拦截任何请求。

## 改了什么

| commit | 内容 |
|---|---|
| `9125450f` | `run_x86_dm_test.py`，1 个文件，+51/-8：<br>- `sriov_round` 去掉 `svm only` 跳过，日志里的 IOMMU 名按后端写（AMD-Vi / VT-d）；<br>- 新增 `IOMMU_BLOCKED` 模式表、`iommu_blocked()` 和 `iommu_budget_ok()`，并附自检。<br>RED `866f3653` amend 而来：amend 加上了 `ovf` / `event` 两类与预算守卫，去掉了 RED 里“只打印前 8 条故障”的 `shortcut:` 注释。没有 hypervisor、DM 或镜像改动。 |

### 设计

- **`sriov_round` 在 `--vmx`（q35 + intel-iommu）下原样运行**：
    - PF 2:0.0 由 VM1 静态持有，VF 1（2:10.2）借给 VM2；
    - 两者的 DMA 都经 VT-d 上下文表项，MSI-X 经 IRTE；
    - VM2 没有 vIOMMU，所以它的 MSI-X 行仍是 `PCI-MSIX-`；
    - 镜像与断言都和 svm 相同。
- **`IOMMU_BLOCKED`**：一张模式表覆盖两种 IOMMU：
    - `dma`：`[hv] IOMMU: DMA blocked: …`，两个后端的 `iommu_fault`；
    - `intr`：`[hv] VT-d: interrupt blocked: …`；
    - `event`：`[hv] AMD-Vi: event N dev …`，AMD-Vi 的非缺页事件；
    - `ovf`：`VT-d: fault records overflowed` 或 `AMD-Vi: event log overflowed`，每次运行只打一次。
  - 驱动轮期间这些行一条都不能出现。QEMU 的 AMD-Vi 不记录 DMA 故障（ADR-0043），所以 svm 上只有 `event` 有意义；VT-d 上 `dma` 与 `intr` 都有意义。
- **预算守卫**：`iommu_budget_ok` 在驱动轮开始时检查之前的日志：
    - 每类少于 `IOMMU_LOUD = 8` 条（与 hypervisor 的 `IOMMU_FAULT_LOUD` 相同：每类先打 8 条，之后每 1024 条打 1 条）；
    - 没有溢出通知。
  - 预算用完时，驱动轮期间“没有拦截”什么都证明不了，所以要先检查预算。它替代了 RED 设计里“只打印前 8 条”的 `shortcut:` 说明。

```mermaid
sequenceDiagram
    participant V1 as VM1（igb，PF 2:0.0）
    participant HV as hypervisor
    participant IO as VT-d
    participant DM as DM（Service VM）
    participant V2 as 实时 VM2（igbvf）
    V1->>HV: sriov_numvfs 2 → 经访客 ECAM 写 NumVFs / VF Enable
    Note over HV: 驱动轮开始：iommu_budget_ok
    DM->>HV: --pt 0x282：HC_DEV_ASSIGN(VM2, 2:10.2)
    HV->>IO: pci_vf_lend → 为 2:10.2 写上下文表项（VM2 的域）
    HV-->>V2: 在 0:9.0 看到 VF
    V2->>HV: 写 MSI-X 表（vBDF 0:9.0）
    HV->>IO: 按主机 BDF 2:10.2 写 IRTE（SID 校验）
    V2->>V1: igbvf ↔ mailbox ↔ igb，VF 链路起来
    V2->>V1: ping VM1 的 PF 3/3
    IO-->>V2: DMA 经上下文表项，MSI-X 经 IRTE 送达
    V2->>HV: 关机，VM2 被销毁
    HV->>IO: quiesce → 释放 RID → 归还 VF
    V1->>HV: sriov_numvfs 0，rmmod igb
    Note over HV: 驱动轮期间：iommu_blocked(...) == []
```

### 设计模式

- 没有新结构：门禁脚本里一张模式表加两个小函数，两个后端共用。

## 验证

- `IOMMU_BLOCKED` 和预算守卫在脚本里自检：
    - 各类故障行与溢出行都能识别，AMD-Vi 的“on”启动行不算；
    - 7 条 DMA 故障时预算还够，第 8 条时不够；
    - 有溢出通知时不够。
- **第 1 轮**（RED `866f3653`，gate 日志目录 `hv-artifacts/rk3588-gates/vtdsriov/` 顶层）：验收 4 项都通过，之后按计划停下（STOP file）：

```
head 866f3653 make X86=vmx test-x86-dm #1 rc=0 time=239s [D-ok on-D-s0]
head 866f3653 make X86=vmx test-x86-dm #2 rc=0 time=252s [D-ok on-D-s0]
head 866f3653 make X86=vmx test-x86-dm #3 rc=0 time=290s [D-ok on-D-s0]
head 866f3653 make test-x86-dm (svm) rc=0 time=290s [D-ok on-D-s0]
```

  这一轮 vmx 的中断数是 29 / 31 / 31。

### 关卡② 证据

日志在 gate 日志目录的 `r2/`。候选 `9125450f`：验收 6 项、关卡② 8 项，共 14 项，全部 rc=0：

```
head 9125450f make X86=vmx test-x86-dm #1 rc=0 time=271s [D-ok on-D-s0]
head 9125450f make X86=vmx test-x86-dm #2 rc=0 time=311s [D-ok on-D-s0]
head 9125450f make X86=vmx test-x86-dm #3 rc=0 time=196s [D-ok on-D-s0]
head 9125450f make test-x86-dm (svm) rc=0 time=293s [D-ok on-D-s0]
head 9125450f make test-x86-linux (svm) rc=0 time=283s [D-ok on-D-s0]
head 9125450f make X86=vmx test-x86-linux rc=0 time=243s [D-ok on-D-s0]
head 9125450f make test-linux rc=0 time=339s [D-ok on-D-s0]
head 9125450f make host-test rc=0 time=6s [local NOT-ON-D]
head 9125450f make test rc=0 time=837s [D-ok on-D-s0]
head 9125450f make test-x86 (svm) rc=0 time=111s [D-ok on-D-s0]
head 9125450f make X86=vmx test-x86 rc=0 time=113s [D-ok on-D-s0]
head 9125450f rk3588 build rc=0 time=5s [local NOT-ON-D]
head 9125450f make test-x86-dm (svm) rc=0 time=289s [D-ok on-D-s0]
head 9125450f make X86=vmx test-x86-dm rc=0 time=278s [D-ok on-D-s0]
```

- **`sriov_round`**：

| 运行 | /init | 中断 |
|---|---|---|
| vmx #1 | 3 s | 34 |
| vmx #2 | 5 s | 32 |
| vmx #3 | 3 s | 34 |
| vmx，关卡② | 5 s | 28 |
| svm（验收 / 关卡②） | 8 s | 32 / 31 |

  vmx 的那一行（#1）：

```
SR-IOV with drivers: VM1's igb link up, sriov_numvfs 2; VF 1 (2:10.2) lent to real-time VM2, /init in 3 s: igbvf at 00:09.0 link up, 3 MSI-X vectors (34 interrupts, VT-d), ping VM1's PF 3/3; VM1 reads it all-ones meanwhile; destroyed: quiesced, given back; VM1 sriov_numvfs 0 (SR-IOV Control clear), igb unloaded cleanly
```

- **驱动轮之前的预算**：
    - vmx 每次都是 `dma` 3 条：前面 edu 一轮有意的探测，dev 0x30 两条、dev 0x100 一条；`intr` 0，没有溢出；
    - svm 0 条。
  - 驱动轮期间两个后端都是 0 条。
- **`test-x86-dm` 的计数**（unhandled 都是 0）：

| | 用户态 io_req | raised | vhost 那次 io_req |
|---|---|---|---|
| vmx（4 次） | 6215–6226 | 49–53 | 3955–3959 |
| svm（2 次） | 6276 / 6270 | 68 / 64 | 4006 / 4002 |

- `test-x86-linux`：svm `io_req 2323 / hsm 2462`，vmx `2309 / 2450`，unhandled 都是 1，与以前相同。
- `make test` 结尾 `ALL PASS`；`test-x86` 的 svm 与 vmx 各 11 项全部通过。
- `r2/vmx.log`（`test-x86` vmx）里有一行 `VT-d: fault records overflowed`，来自那边自己的故障场景，与 `test-x86-dm` 无关。

### gate 镜像

不变：两个 sha256 pin 都没有改，DM 仍是 `0767fc78`。

## 独立审查

协调者没有给出这一片独立审查的细节，这里只记录 RED（`866f3653`）到最终提交（`9125450f`）之间的变化：预算守卫与完整的 `IOMMU_BLOCKED` 模式表。

## 墙钟

- 2026-12-21：
    - 02:21 开始（上一片的文档提交 `0aa60423` 之后）；
    - 02:24 RED；
    - 02:42 第 1 轮验收写完；
    - 02:43 amend；
    - 03:44 关卡② 的 `sum` 写完。
- 之后是本文档。

## 已知缺口

- ~~**一个 VM 拿同一 PF 的两个 VF**：同槽第二个 VF 被拒（shortcut）。~~（2026-12-24 补：已修复，x86 也把 VF 换到下一个空 slot，DM 接受两个 `--pt`，见[报告](2026-12-24-x86-two-vfs.md)）
- **PF BAR 的信任**：借出期间持有者仍能经 PF 的 BAR 干扰 VF。
- **VF BAR 只放进内存窗口**（shortcut）。
- **根总线上的 PF 不放置 VF BAR**（shortcut）。
- **访客 MCFG 只含 bus 0**。
- **`check-commit-message` 不接受 `[build]` 领域**。
- **VM2 的 igbvf dmesg 没有检查 WARNING**。
- **驱动轮之后 VM1 里留着 `sriov_drivers_autoprobe` 0 与 i2c-algo-bit**。
- **D 上 vmx 的耗时有波动**：这一轮 `test-x86-dm` vmx 在 196–311 s 之间。
