# ARM：Cortex-A55 勘误 2441007 与 Cortex-A76 勘误 4193800，TLBI 重复执行

日期：2026-12-26　状态：完成（fix `aff28f47`）　Jira：HV-8

## 问题

Linux Kconfig 对 2441007 的描述：极少数情况下，受影响的 A55（所有版本）处理不好一个核上的 break-before-make 与另一个核访问
同一页之间的竞争，可能让一次写落到已经解除映射的页上。规避：TLB 失效序列执行两遍（TLBI、DSB、TLBI、DSB）。
Linux 把这个选项标为 rare，并写「不确定就选 N」。

对 hypervisor 的意义不同：页从一个 VM 收回之后会交给另一个 VM 或 Service VM（内存回收、VM 销毁、memory region 删除、
stage-2 拆块）。晚到的写会落进别人的内存。本板有 4 个 A55。

## 步骤

1. 列出每处广播 TLBI（stage-2 `vmalls12e1is`、EL2 的 `vae2is`）和依赖它完成的后续动作，找出会把页交给别人的路径。
2. 决定重复哪些、是否按 MIDR 判断、开销多大；本地（非广播）TLBI 是否涉及。

## 验证

QEMU 与真机都不能稳定复现该勘误，如实写明。RK3588 至多 2 次上电：Linux 回归，外加回收、销毁路径的开销对比。

## 决定

- **D1**：`stage2_flush_vmid` 在 `tlbi vmalls12e1is; dsb ish` 之后再执行一次广播 TLBI 和 `dsb ish`，与 KVM 相同，用 `tlbi vale2is, xzr`。**无条件执行**：本板每个核都受影响（A55 2441007，A76 4193800）；只看发出核的 MIDR 在 big.LITTLE 上是错的，因为需要规避的是执行写的那个核。
  - 已对照 KVM 源码核对 [读 `archive/linux-6.12.103-i2c`]：
    - `__kvm_tlb_flush_vmid`（`kvm/hyp/nvhe/tlb.c:235-246`）的顺序是 `tlbi vmalls12e1is`，然后 `__tlbi_sync_s1ish_hyp()`，然后 `isb()`，最后 `exit_vmid_context`；
    - `__tlbi_sync_s1ish_hyp()`（`asm/tlbflush.h`）是 `dsb(ish)` 加上 `__repeat_tlbi_sync(vale2is, 0)`，即 `tlbi vale2is, 0; dsb ish`；
    - `exit_vmid_context` 恢复 VTTBR，然后 isb。
  - 我们的顺序与此相同：`tlbi vmalls12e1is; dsb ish; tlbi vale2is, xzr; dsb ish; isb`，然后恢复 VTTBR 并 isb。
- **D2**：`el2_mmu.c` 的两处 `vae2is` 不改，各加一行注释说明原因：
  - `cpu_arch_unmap_ram`：每 pCPU 一个窗口，没有第二个 PE 经它写入；
  - `cpu_arch_unmap_ram_slot`：槽的属主只在 sbuf 的 busy 下写入，而 `sbuf_setup` 在 unmap 时持有 busy。
- **D3**：今天保护每条路径的不变量写进 `stage2_flush_vmid` 的注释（简写）：页易手之前，目标的 vCPU 已停下或从未运行。
- **D4**：不加测试。QEMU 不模拟这个竞争，真机也无法稳定复现；反汇编检查只能防止回退，不加。
- 严重程度：今天树里没有一条路径满足勘误的前提。
- 开销：用一份只用于板上、不提交的 diff 测 `stage2_flush_vmid`（CNTVCT 计时，循环上千次）。

## 最终做法

fix `d73ba263`（一个提交，没有测试提交），基于 `8c6bbe94`。分析在 `rk3588-gates/tlbi2/red/scope.md`。
来源标记：[读] 读过的本地源码；[网] 只来自网页；[记] 凭记忆，没有对照原文。RED 发现范围要扩大一项：A76 的 4193800，见下表。

### 勘误与本板的核

| 勘误 | 受影响的核 | 本板 | Linux | 来源 |
|---|---|---|---|---|
| Cortex-A55 2441007：一个核做 break-before-make 时，另一个核对同一页的写可能落到已解除映射的页上 | A55 所有版本 | 4 个 A55（r2p0）都受影响 | `ARM64_ERRATUM_2441007`，rare，默认 N | [读] Linux 6.12.103 Kconfig、`cpu_errata.c` |
| Cortex-A76 4193800（CVE-2025-10263）：广播 TLBI 完成之后，有些访问可能还没完成 | A76 所有版本（还有 A77、A78、X1、N1、V1 等） | 4 个 A76（r4p0）都受影响 | `ARM64_ERRATUM_4118414`，默认 y | [读] 同上与 `silicon-errata.rst`；与 TF-A TFV-17、Xen XSA-493、oss-security 的对应 [网] |
| Cortex-A76 1286807（重复 TLBI） | r0p0–r3p0 | r4p0 不受影响 | — | [读] `cpu_errata.c` |

Arm 的勘误说明（SDEN）原文没有找到公开版本。A55 2441007 的细节只有 Kconfig 的一句话。

### 前提

另一个 PE 上有一次**写**正经要失效的项进行、尚未完成，同时本 PE 发出**广播** TLBI 并以 `dsb ish` 等它完成：DSB 可能在那次写
全局可见之前就完成了 [网：TF-A TFV-17]。读不受影响，只有多核受影响 [网：XSA-493、oss-security]。本地（nsh）TLBI 不涉及 [读：KVM
的本地变体不重复]。规避是在完成的 DSB 之后再做一次任意广播 TLBI 加一次 `dsb ish` [读：Linux `tlbflush.h`、KVM `nvhe/tlb.c`]。
要做的是发出 TLBI 的核，但需不需要做取决于执行写的那个核：只看发出核的 MIDR 在 big.LITTLE 上是错的。TF-A 写的是 "If any listed core is present, all cores must
implement the workaround" [网]；Linux 的 capability 类型 [读]，它"一个核匹配就全系统打开"的语义 [记]。

### 广播 TLBI 的调用方，以及今天为什么没有一条满足前提

| 位置 | 之后页交给谁 | 能经旧项写入的 PE 在 TLBI 时 |
|---|---|---|
| `stage2_flush_vmid` ← `hc_mem_region`（UNMAP / PROTECT / MAP、拆块、回滚） | UNMAP 之后 DM 可能把页交给别人 | STARTED 的目标必须已暂停并 quiesced（否则 EBUSY），CREATED 的从未运行 |
| `stage2_flush_vmid` ← `vm_arch_dev_assign / deassign`、`pci_vdev_assign / release` 的 BAR 映射 | 设备交还 | 只在目标 CREATED 时执行（release 只在销毁时） |
| `stage2_flush_vmid` ← `stage2_destroy`（销毁、创建失败回滚） | 表页回池，RAM 由 DM 回收 | vCPU 都已 OFF 或停下，park / put 以 `dsb ish` 结束 |
| `stage2_flush_vmid` ← stage 2 创建 | 新 VM | 还没运行 |
| `cpu_arch_unmap_ram`（每 pCPU 的 EL2 窗口，`vae2is`） | 不换主 | 只有本 PE 经它写入，前提要求是另一个 PE |
| `cpu_arch_unmap_ram_slot`（sbuf 槽，`vae2is`） | Service VM 之后可复用该页 | 槽的属主只在 sbuf 的 busy 下写，`sbuf_setup` 解除映射时持有 busy；写在 release 之前已全局可见 [记：multi-copy atomic] |
| `vm.c` 的 `tlbi vmalls12e1` / `vmalle1`、`el2_mmu.c` 的 `tlbi alle2` | — | 本地 TLBI，不涉及 |
| SMMUv3 的 TLBI 命令 | — | 不是 CPU，不涉及 |

不变量：页离开它的属主之前，所有可能经旧项写入的 PE 都已完成写入。评审逐条核对了暂停与
停止路径：vCPU 离开硬件之后，`pause_ack` 以 release 写入，`vm_pause_query`（`stopped()` 与 `hc_mem_region` 都经过它）以 acquire 读取，
所以 guest 的写先于页的交出 [release/acquire 在该勘误下仍然足够：记]。

### 修复

- `stage2_flush_vmid`：`tlbi vmalls12e1is; dsb ish` 之后加 `tlbi vale2is, xzr; dsb ish`，然后才 `isb` 与恢复 VTTBR，顺序与 KVM 的
  `__kvm_tlb_flush_vmid` 相同（D1）。**无条件执行**：本板每个核都受影响，QEMU 上多做一次无害。哑操作对 EL1&0 体制下的写同样有效，
  依据是 Linux / KVM 的做法 [读]，不是 Arm 原文 [记]。
- `el2_mmu.c` 的两处 `vae2is` 不改，各加一行注释说明原因（D2）；不变量写进 `stage2_flush_vmid` 的注释（D3）。

**严重程度**：今天没有一条路径满足前提，属于纵深防御。不变量不在本地，容易被以后的路径打破：一旦允许对运行中的 VM 做 UNMAP /
PROTECT（气球、热拔、写保护跟踪脏页），这个勘误就成为真实问题，这两行必须先就位。CVE-2025-10263 本身能绕过 stage-2 保护 [网]。

**不加测试**（D4）：QEMU 不模拟这个竞争，真机上无法稳定复现。反汇编检查只能防止有人删掉这两行，证明不了有效，不加。

### 门禁

fix `d73ba263`（`gate/sum`；合入的提交只是换了基底，hypervisor 代码相同），全部通过：

- QEMU（D）：`make test`，59 行 `ALL PASS`，与 develop 相同；`make test-linux` ×2；30 分钟 soak（1801 s，30 个样本）；`dm_tee`。Linux 与 soak 的日志里没有 `unhandled sysreg`、Oops 或 lower-EL exception。
- 本机：host-test 98 行 PASS，静态检查通过；x86 与 develop 一致；反汇编里 `stage2_flush_vmid` 的 3 处内联都是新序列。

### RK3588

1 次上电（`board/sum`），跑的是 fix 加板上计时代码的构建（`f51751df`）。计时只在创建 stage 2 时、该 VM 的 vCPU 出现之前执行，其余部分与 fix 相同。
`hv-boot-linux.py`，`HV_SEA=1`：VM0、VM1、VM2 都应答，VM2 内存回收与 PMU 采样正常，外部 abort 检查通过；日志里没有 `unhandled sysreg`、Oops 或 lower-EL exception。不带计时的构建（`2d32a719`）没有单独上板。

### 开销

A55（pCPU0）上连续 4096 次，CNTVCT 24 MHz 计时，每次都包含 VTTBR_EL2 的换入、isb 与恢复：

| 序列 | 每次 |
|---|---|
| 一次 TLBI（旧） | 0.183 µs |
| 两次 TLBI（fix） | 0.325 µs |

每次多 0.142 µs。A76 没有数据：这次启动没有在 A76 上创建 VM。测量时没有别的 VM 在跑，系统繁忙时 DVM 广播的耗时没有测。

### 已知缺口

1. 放开对运行中 VM 的 UNMAP / PROTECT 之前，先确认这里的两行仍在，并重新核对上面的调用方表。
2. EL2 窗口的两处 `vae2is` 依赖「只有本 PE 写」和 sbuf 的 busy 交接；任何一条变了都要补上重复的 TLBI。
