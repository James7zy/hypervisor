# ARM：推测执行 AT 指令的勘误（Cortex-A55 1530923）与 vCPU 切换

日期：2026-12-25　状态：完成（fix `8c6bbe94`）　Jira：HV-8

## 问题

ADR-0019 的已知缺口：「RK3588 A76/A55 推测性 AT 勘误（1165522/1530923）：切换路径未做勘误要求的序列。触发 = RK3588 bring-up」。
触发条件早已满足。板上实测 MIDR：A55 为 r2p0（`0x412fd050`），A76 为 r4p0（`0x414fd0b0`）。按 Linux 的勘误表，1530923 影响
A55 r0p0–r2p0，即本板受影响；1165522 是否影响 r4p0 由 RED 核对。

勘误（Linux Kconfig 的描述）：Guest 上下文切换期间推测执行 AT 指令，可能留下错误的 TLB 项。KVM 的规避：在寄存器混合的窗口里
置 `TCR_EL1.EPD0/EPD1` 禁止 stage-1 walk，并保持 `SCTLR_EL1.M=1`，切换完成后按 SCTLR、ISB、TCR 的顺序恢复。

我们的切换路径不同：先装 VTTBR，再恢复 EL1，最后 `tlbi vmalle1`。这可能已经清掉窗口里留下的项，但没有人按勘误逐个窗口核对过，
也没有核对其它改写 VTTBR / HCR 的路径（按 VMID 失效 TLB、空闲、fresh load、VM 销毁）。

## 步骤

1. 列出每个"EL1&0 寄存器、VTTBR、HCR_EL2.VM 不属于同一个上下文"的窗口，逐个判断留下的 TLB 项会不会被之后的访问用到。
2. 有漏的窗口才改，用最小的序列；没有漏就只写明理由与不变量，关闭 ADR 的缺口。

## 验证

有代码改动时：全套 QEMU 门禁、RK3588 压力与 Linux 回归（至多 2 次上电）、切换开销。只有文档时不上板。

## 不变量（RED 分析，简写）

- **I1**：入上下文写 EL1&0 转换寄存器之前，VTTBR_EL2 已写好并 isb（`stage2_activate` 在 load/resume 里先调用）。混合窗口里的推测项只会带入 VMID。
- **I2**：switch-in 时最后一次写 EL1（el1_restore 以 isb 结束）之后，本地刷入 VMID：resume 用 `tlbi vmalle1`，load 用 `tlbi vmalls12e1`。从这里到 eret 不再改 EL1、VTTBR 或 HCR.VM。
- **I3**：一个 VMID 在某 PE 上运行之前，必须先在该 PE 上经过 I2；`stage2_flush_vmid` 借用 VTTBR 后恢复，被借用的 VMID 不是本 PE 的驻留者（相同时状态一致）。
- **I4**：HCR_EL2.VM 在 I2 的刷新之前已经是 1，并一直保持。改动前，每个 pCPU 第一次 load 违反这一条（G1）。

## 决定

- **D1**：不做 KVM 的 EPD 序列。顺序是 VTTBR 先、EL1 次、入 VMID 的 tlbi 最后，已经覆盖了所有会产生后果的窗口（I1–I3）。
- **D2**：G1 用一行关闭。`vcpu_arch_load` 在 `stage2_activate` 之后、`el1_restore` 之前写 HCR_EL2（vCPU 自己的值，VM=1）。el1_restore 的 isb 在 tlbi 之前，所以写入在刷新前已同步，stage 2 关闭时生成的项不会在该 VMID 下留存。不按 MIDR 区分，对所有核成立。
  - 核对 EL2 在 load 与进入 guest 之间的行为：
    - HCR 的 IMO/FMO/AMO 与 host 值相同，TGE、E2H 都是 0，所以中断路由不变；
    - TWI、TSC、TVM、TID3、TSW、TIDCP、TACR、TERR、TLOR 只作用于 EL1/EL0；FWB 只影响 EL1&0 体制；
    - `vcpu_arch_run` 的 TWI 翻转、TVM 切换（vmexit.c）和 CPU_ON 复制的 hcr_el2（vpsci.c）都在 `vcpu_arch_run_asm` 里重新写入，提前写的值只活到这次进入；
    - irq_handler 的 TWI 写入原本就在这段时间里写 cv 的值，VM=1。
  - 受影响的只有每个 pCPU 的第一次 load（包括 load 之后 vCPU 还没运行就再次 load 的情况）。HCR_EL2 只在 cpu.c / secondary.c 的启动路径里写 host 值，EL2 不会让核掉电重启；第一次 run_asm 之后 VM 恒为 1。
- **D3**：不加测试。现有手段都无法显示这个勘误：QEMU 不实现它，host 测试只能复述代码顺序，板上压力测试分不出结果。另外改正两处注释：
  - `vcpu_arch_resume`：写明顺序与 tlbi 维持的是 I1/I2，避免有人为了 ASID/VMID 标签优化去掉 tlbi，却不补勘误序列；
  - `stage2_flush_vmid`：删去 "EL2 never walks stage 1/2 itself"（推测 AT 下不成立），改为说明 I3。
- 严重程度：理论缺口，没有观察到任何现象。

## 最终做法

fix `8c6bbe94`（一个提交，没有测试提交），基于 develop `035d2cb2`。门禁跑在评审前的 `467b534a` 上；之后只折叠了注释和提交信息的措辞，
hypervisor.bin 与它字节相同。分析在 `rk3588-gates/specat/red/scope.md`，其中 [读] 是读过的源码或网页，
[记] 是凭记忆、没有对照 ARM ARM / TRM 原文的内容。

### 哪些勘误适用于本板

| 勘误 | 受影响版本 | 本板 | 来源 |
|---|---|---|---|
| Cortex-A55 1530923：推测执行的 AT 在 guest 切换中分配错误 TLB 项 | r0p0–r2p0 | **A55 r2p0（`0x412fd050`）受影响** | [读] Linux 6.12.103 `arch/arm64/kernel/cpu_errata.c` 的 `MIDR_RANGE(MIDR_CORTEX_A55, 0, 0, 2, 0)` 与 Kconfig；补丁原文（lkml，2019） |
| Cortex-A76 1165522：同类 | r0p0–r2p0 | **A76 r4p0（`0x414fd0b0`）不受影响** | [读] 同上，`MIDR_RANGE(MIDR_CORTEX_A76, 0, 0, 2, 0)` |

Arm 的勘误说明（SDEN）原文没有找到公开版本，勘误的含义依据 Linux 补丁的描述。本工程镜像里只有一条 AT 指令
（`data_abort.c` 的 `at s12e1r`，ISV=0 的 MMIO 解码用），它是唯一可能被推测执行的 AT。

### 窗口与关闭的理由

| 窗口 | 关闭的理由 |
|---|---|
| resume：`stage2_activate` → `el1_restore` → `tlbi vmalle1` | I1：EL1 混合时 VTTBR 已是入 VM 的，错项只会带入 VMID；I2：随后的 `tlbi vmalle1` 清掉它们 [记：vmalle1 清当前 VMID 的 stage 1 与组合项] |
| 两个 VM 或兄弟 vCPU 共用一个 pCPU | 同上，错项不会带出 VMID |
| fresh load：`stage2_activate` → EL1 清零与恢复 → `tlbi vmalls12e1` | I2：stage 1、stage 2 与组合项全部刷掉 |
| **首次 load 的 tlbi 之后、`vcpu_arch_run_asm` 写 HCR_EL2 之前**（HCR_EL2.VM 还是 host 的 0） | 改动前**理论上开着**：两级都关时留下的项带入 VMID，之后没有刷新 [记：HCR_EL2.VM 允许缓存在 TLB 里]。现在由 I4 关上 |
| put / block、空闲 | 只读 EL1，或上下文一致；别的 vCPU 切入前先 resume / load 刷新 |
| `stage2_flush_vmid` 借用 VTTBR | I3：被借用的 VMID 不是本 PE 的驻留者，它下次在本 PE 上运行前一定先刷新 |
| VM 销毁后 VMID 复用 | 新 vCPU 的第一次运行走 fresh load 的 `vmalls12e1` |
| EL2 自己的 AT | 在 guest 的 abort 退出里执行，不是推测，上下文一致 |

上面的 I1–I4 见「不变量」一节。架构上 EL2 不得为 out-of-context 的 EL1&0 体制做推测遍历 [记]；两级都关时推测 AT
不分配 TLB 项 [记]；SCTLR_EL1.M 的复位值 [记]。

### 修复

`vcpu_arch_load` 在 `stage2_activate` 之后加一行 `SYSREG_WRITE(HCR_EL2, v->arch.hcr_el2)`：stage 2 在刷新之前已经打开
（`el1_restore` 的 isb 把它排在 tlbi 之前）。另外改写 `vcpu_arch_resume` 和 `stage2_flush_vmid` 的注释，写明它们靠什么挡住这个勘误。
不做 KVM 的 EPD 序列（D1）。

**严重程度**：理论缺口，没有观察到任何现象。要出问题，受影响的 A55 得在两级都关时为一条推测执行的 AT 分配 TLB 项，并且正好落在
guest 之后关着 MMU 访问的地址上，时间只在每个 pCPU 第一次 load 后的几微秒里。QEMU 不模拟这个勘误，没有测试能显示它，
所以不加测试（D3）。

### 门禁

fix `467b534a`（`gate/sum`），全部通过：

- QEMU（D）：`make test`，59 行 `ALL PASS`，与 develop 相同；`make test-linux` ×2，6 处中止步骤都干净；30 分钟 soak（1801 s，30 个样本）；`dm_tee`。Linux 与 soak 的日志里没有 `unhandled sysreg` 或 Oops。
- 本机：host-test 98 行 PASS，静态检查通过；x86 的 .bin 与去掉调试信息的 ELF 和 develop 一致。

### RK3588

1 次上电（`board/sum`）。`hv-boot-linux.py`，`HV_SEA=1`，hypervisor `8ccaf3d4`：VM0、VM1、VM2 都应答，VM2 内存回收与 PMU 采样正常，外部 abort 检查通过；整份日志没有 `unhandled sysreg`、Oops 或 lower-EL exception。

切换开销没有测：多出的一次 `msr` 只在 fresh load（启动、CPU_ON、SYSTEM_RESET 之后）执行，resume 路径没有变。勘误窗口本身无法在板上观察，这次运行只说明改动无害。

### 已知缺口

1. ~~**Cortex-A55 勘误 2441007**（TLBI 可能要做两遍，所有版本都受影响）本片没有处理。~~ 2026-12-26 补：已处理，A76 的
   4193800 一并覆盖（[spec](2026-12-26-arm-repeat-tlbi.md)）。
2. **重开条件**：为了 ASID / VMID 标签优化去掉每次切换的 TLBI 时，必须补上 KVM 的 EPD 序列（`vcpu_arch_resume` 的注释写明了这一点）。
