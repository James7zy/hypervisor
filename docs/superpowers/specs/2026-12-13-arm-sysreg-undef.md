# ARM：未模拟的系统寄存器陷入改为向 guest 注入 UNDEF

> 2026-12-13。**来源**：[单步越过 EL2 模拟的指令](2026-12-12-arm-guest-step-emul.md) 与 [FEAT_FGT 清零](2026-12-12-arm-fgt-init.md) 两次审查都指出"arm64 没有向 EL1 注入异常的路径"，进度记在 Jira HV-204。
> **风险**：R2（改变 guest 访问未模拟寄存器时看到的行为；新增 EL1 异常注入）。
> **时间盒**：一天。**状态**：已实现；关卡② 第一轮 CHANGES REQUIRED（trace/BRBE 仍读 0、注释过时、CSV2），已改；第二轮 PASS with nits，已改。

## 背景与决定

`handle_sysreg_trap` 的默认分支对所有没模拟的陷入一律读 0、写丢弃、打日志。这对两类寄存器是错的：
- **被隐藏特性的寄存器**（PMU、AMU、trace，以及 FGT 陷入的 GCS/THE/LS64 等）：ID 寄存器已经告诉 guest 这些特性不存在。真 CPU 上访问它们会触发未定义指令异常，guest 的内核据此报错或回退；读 0 则让错误悄悄过去。
- KVM 对这类访问注入 UNDEF（`kvm_inject_undefined`），是同样的做法。

架构上**存在**的寄存器保持读 0、写丢弃：
- 调试空间（Op0=2，但不含 Op1=1：那是 trace 和 BRBE，两者都被隐藏）里 vdebug 不影子的那些（DCC、DBGCLAIM、MDRAR 等，每个 CPU 都有）；
- RAS 错误记录（ERRIDR_EL1 读 0 即"没有记录"，ERRSELR/ERX* 随之无意义；guest 看得到 RAS）；
- GIC CPU 接口（Op0=3 Op1=0 CRn=12）里没单独模拟的 ICC 寄存器。

决定（2026-12-13）：默认分支按上面分成两类。属于后者的保持原样；其余的打印同一行日志并加 ` -> UNDEF`，然后向 guest 的 EL1 注入未定义指令异常：
- ELR_EL1 = 陷入指令的地址，SPSR_EL1 = 陷入前的 PSTATE，ESR_EL1 = EC 0（unknown）、IL 照陷入时的；
- 返回地址 = VBAR_EL1 + 按来源模式选的同步向量（EL1h 0x200、EL1t 0x000、EL0 AArch64 0x400、AArch32 0x600）；
- 新 PSTATE 照 KVM `enter_exception64`：EL1h、DAIF 全屏蔽；NZCV、DIT、PAN 保留，SCTLR_EL1.SPAN 为 0 时置 PAN，SSBS 取 SCTLR_EL1.DSSBS；SS、IL、UAO、BTYPE 清零。
  SS 清零即上一片"不做"里要求的：被单步的 guest 进异常处理时不再带着单步状态。

此时 EL1 系统寄存器仍是当前 guest 的（只在上下文切换时保存），所以直接写硬件。

同时照 KVM 把 ID_AA64PFR0_EL1.CSV2 封顶到 1：CSV2_2 的 SCXTNUM_EL0/EL1 在 HCR_EL2.EnSCXT 清零时陷入，现在会 UNDEF，
不能再把这个特性报给 guest。

## 设计

设计模式：两个纯函数 `guest_exc_vector()` / `guest_exc_pstate()` 放在 `arch/vm.h`，紧挨 `guest_skip_insn()`（同样是"改 guest 的返回 PSTATE"）；
`inject_undef()` 是 vmexit.c 里的静态函数，只做寄存器读写。没有引入新结构；以后要注入 abort 时复用这两个纯函数，另写 ESR/FAR。

## 验证

- host `data_abort_test` 新增 `test_guest_exc`：32 种模式的向量偏移，PSTATE 各位的保留、置位、清零。6 个变异（EL1t 偏移、丢 DIT、SPAN 取反、不置 SSBS、保留 SS、AArch32 判反）全部失败。
- 新 QEMU 场景 `test-qemu-undef`（cortex-a72，加入 `make test`）：
  - EL1h 读 PMCR_EL0：进 SPx 同步向量，ESR EC 0 且 IL=1，ELR 指向 mrs，SPSR 为之前的 PSTATE（EL1h、Z、I 屏蔽、D 清），处理函数里 DAIF 全屏蔽，目标寄存器不变；
  - EL1t 写 PMCR_EL0：进 SP0 同步向量，SPSR 显示 EL1t；
  - DBGCLAIMCLR_EL1 读：读 0、无异常。
  - 变异"仍然读 0"：10 项失败。
- Linux 门禁与 RK3588 上次上板都是 0 条 `unhandled sysreg`，说明 Linux guest 不碰这些寄存器，改成 UNDEF 不影响它们；6 项门禁（见 Jira 评论）。

## 不做

- EL0 来源（0x400）与 AArch32 来源（0x600）只有 host 测试：SVM 用例都在 EL1 运行。
- ~~不注入 abort（外部 abort、SError）：目前没有需要的地方。~~ 2026-12-24 补：同步外部 abort 已经注入，用于 guest 访问没有设备的地址，复用了这里的 `guest_exc_vector` / `guest_exc_pstate`，`inject_undef` 的主体抽成了共用的 `inject_sync`（[报告](../../reports/2026-12-24-arm-external-abort.md)）。SError 仍不注入。
- FEAT_NMI 的 PSTATE.ALLINT、MTE 的 PSTATE.TCO 不处理：MTE 被隐藏；FEAT_NMI 没被隐藏（QEMU `-cpu max` 有，KVM 则把它藏起来），
  但 Linux 6.12 不置 SCTLR_EL1.NMI，ALLINT 不起作用。
- ID_AA64PFR1_EL1.CSV2_frac 为 2（CSV2_1p2）同样表示有 SCXTNUM，没有封顶（KVM 6.12 一样）；QEMU 与 RK3588 上为 0，代码里有 `shortcut:`。
- CSV2 封顶到 1 后，CSV2_3 的核（如 `-cpu max`）上 Linux guest 会把 Spectre-BHB 报成 Vulnerable（`supports_csv2p3()` 变假，
  而 ARCH_WORKAROUND_3 返回 NOT_SUPPORTED）；Spectre-v2 仍是 Not affected。功能不受影响，Linux 门禁用 cortex-a72（CSV2=0）。
- RK3588 的 A55/A76 上，ACTLR_EL2 没放开的 IMPDEF 寄存器（CPUECTLR_EL1、CPUPWRCTLR_EL1、ACTLR_EL1）会陷入并 UNDEF，
  以前是读 0。主线 Linux 不碰它们；厂商内核可能碰，上板时看日志里的 `-> UNDEF`。
  2026-12-25 补：上一句只对写成立，当时没有实测。板上实测（develop，固件留下 `ACTLR_EL2 = 0`）：CPUACTLR_EL1 的写陷入 EL2 并 UNDEF，但 CPUECTLR_EL1、CPUPWRCTLR_EL1、CLUSTER* 的读不陷入，直接读到硬件值；ACTLR_EL1 不是 IMPDEF 寄存器，读写都不陷入。现在 `HCR_EL2.TIDCP` 让 IMPDEF 寄存器的读写都 UNDEF，`TACR` 让 ACTLR_EL1 读物理值、写忽略（[spec](2026-12-25-arm-impdef-sysregs.md)）。
