# ARM guest 自托管调试：每个 vCPU 的断点、观察点、单步与 OS lock

> 2026-12-12。**来源**：[hv009 陷入收敛](2026-12-03-hv009-trap-reduction-design.md) 记下的缺口（"guest 里的硬件断点与单步因此不可用，要支持就得按 vCPU 切换这些寄存器"），[RK3588 Linux VM](2026-12-10-rk3588-linux-vms.md) 记为后续缺口；进度记在 epic HV-3。
> **风险**：R3（隔离与 vCPU 切换路径；调试寄存器若跨 vCPU 泄漏，一个 VM 的断点会打到另一个 VM）。
> **时间盒**：1 个工作日。**状态**：已实现；关卡② CHANGES REQUIRED（6 条已修，见文末）。

## 背景与决定

MDCR_EL2 让 guest 的调试寄存器全部陷入（ADR-0017 加固），陷入后一律读作 0、写入丢弃，并各打印一行
`unhandled sysreg`。两个 Linux VM 每次启动都打这些行（MDSCR_EL1、OSLAR_EL1、OSDLR_EL1）。guest 里的
gdb 硬件断点、观察点、`PTRACE_SINGLESTEP`、kgdb、kprobes 的单步都不可用。

决定（2026-12-12）：保持陷入，在软件里给每个 vCPU 维护一份调试影子；guest 每次写入时同步到硬件，
切入 vCPU 时（load/resume）写回硬件。不改成"不陷入 + 切换时保存/恢复"，理由：
- 调试寄存器只在用户调试时才被访问，陷入的开销可以忽略；
- 影子是唯一的真值，切出（put/block）不用读硬件；
- DCC、claim tag、MDRAR 仍然陷入、读作 0，guest 碰不到外部调试器的通道。

## 设计

设计模式：沿用 vCPU 影子寄存器的既有写法（同 vtimer 的 `cntv_*`、`cntp_*`：陷入/切换时写回），
纯逻辑与写硬件分开（同 `id_filter.c` 的 asm-free 拆分，便于 host 测试）。不引入新结构。

- `arch/vdebug.h` / `vmexit/vdebug.c`（asm-free）：`struct vdebug` 含 MDSCR_EL1（只留 MDE、KDE、TDCC、SS）、
  断点对 BVR/BCR、观察点对 WVR/WCR、虚拟 OS lock。
  > 2026-12-28 补：BVR 原先丢掉 [1:0]，上下文 ID 断点因此比错；现在整个 64 位照写入值保存，WVR 仍去掉 [1:0]。见 [spec](2026-12-28-arm-debug-trace-gaps.md)。
  - `vdebug_access` 处理 Op0=2、Op1=0 的这些寄存器：OSLAR 写锁位；OSLSR 读回 OSLM=0b10 与锁位；
    OSDLR、DBGPRCR 读作 0、写入丢弃（Linux 启动时写 OSDLR=0）。超出 CPU 实有对数的读作 0、写入丢弃。
    其余调试寄存器返回 false，仍走默认分支。
  - `vdebug_mdscr_hw`：OS lock 锁着时，硬件 MDSCR 为 0（锁着时断点、观察点、单步都不生效）。
  - `vdebug_reset`：全部关闭，OS lock 锁着（同 PE 复位）。
- `guest/vm.c` 的 `vdebug_restore`：按 CPU 实有对数写断点/观察点对、物理 OSLAR=0（PE 复位后物理 OS lock
  是锁着的，会挡住 guest 的一切调试异常）、MDSCR，`isb`。在 `vcpu_arch_load`（先 `vdebug_reset`）与
  `vcpu_arch_resume` 调用。
- `vmexit.c` 的 `handle_sysreg_trap`：Op0=2、Op1=0 先交给 `vdebug_access`；写入后立即 `vdebug_restore`。
  每个 pCPU 第一次遇到这类陷入时打一行 `[hv] vdebug: pCPUn traps guest debug registers`。Linux 门禁原来靠
  每个 pCPU 上"OSLAR 写入 unhandled"那一行证明 MDCR_EL2 在该 pCPU 生效；那一行没了，改查这一行，
  并要求不再有任何 Op0=2 寄存器落到 unhandled。
- `struct vcpu_arch` 末尾多了 176 字节，`struct vcpu` 通用尾部的 `state`/`launched` 固定偏移随之移动
  （`check_offsets_target.c` 0x50C/0x510 → 0x5BC/0x5C0；汇编不读它们）。linux_smmu 镜像多约 1 KB，
  `__stack_top` 0x401ff400，离上限约 3 KB。
- `id_filter.c`：ID_AA64DFR0_EL1 的 BRPs、WRPs、CTX_CMPs 截断到 6 个断点、4 个观察点
  （cortex-a72、RK3588 的 A76/A55 都正好是 6/4）。

EL2 不受 guest 断点影响：MDCR_EL2.TDE=0，调试异常的目标 EL 是 EL1，比它高的 EL2 上调试异常不产生。
所以不需要屏蔽 BCR/WCR 的 HMC 位。

## 验证

- host：
  - `vdebug_test`：复位状态；MDSCR 可写位；OS lock 与硬件 MDSCR；每一对各进各的槽、去掉 RES0 位；
    超出实有对数时读 0、写入丢弃、影子不变；OSDLR/DBGPRCR；不归它管的寄存器返回 false、值不动。
  - `id_filter_test`：DFR0 计数在上限以内不变、超过时截断。
- QEMU 新用例 `test-qemu-debug`（profile svm_ctxsw，两个 vCPU 共用 pCPU0，加入 `make test`）：
  - vCPU0：OS lock 复位时锁着，OSLAR 解锁；断点打到 target()；
  - vCPU1（同一 pCPU 上冷启动）：读不到 vCPU0 的任何状态；自己打开调试后调用 target() 不陷入；
    自己的观察点在写 wvar 时触发；
  - 切回 vCPU0：它的断点仍然触发；vCPU1 的观察点不触发；锁上 OS lock 后断点不触发，解锁后再次触发；
    单步正好走一条指令（ELR = 被单步指令 + 4）。
  - forbid：`unhandled sysreg`。
  - 写单步测试时踩到一处：PSTATE.D 为 0 时写 MDSCR.SS=1，单步状态机马上 active-pending，
    下一条指令前就触发。这是架构规定，不是 hypervisor 的问题。用例和 Linux 一样，先屏蔽 D 再置 SS。
- 变异：
  - host：`vdebug.c` 16 个变异全部失败（不截断、计数差一、复位时不锁、MDSCR/BCR/BVR 可写位放宽、
    对数差一、BCR/WCR 写进 BVR/WVR、OSLAR 不只看 bit0、OSLSR 不带 OSLM、多认寄存器、译码放宽、
    锁着时 MDSCR 照样生效）。
  - QEMU `test-qemu-debug`：resume 不写回、load 不写回、写入不立即同步硬件、锁着时 MDSCR 照样生效、
    整个 vdebug 分支去掉，全部失败。
  - load 不写回的变异，第一版用例没抓到：vCPU1 先写了 OSLAR，那次写入把它自己的影子整套写回硬件，
    盖掉了 vCPU0 留下的状态。补了一项：vCPU1 在碰任何调试寄存器之前调用 target()，不得陷入。
  - 去掉物理 OSLAR 清零：QEMU 上用例照样通过，说明 QEMU 生成调试异常时没把物理 OS lock 算进去。
    真机上 PE 复位后 OS lock 是锁着的（Linux 裸机启动时也要先清它），所以保留；这一点只能在板上验证。

## 不做

- 被单步的指令陷入 EL2、由 hypervisor 模拟（`elr_el2 += 4`）时，没有清 SPSR_EL2.SS，单步异常会晚一条指令。已由 [模拟指令时清 SS 一片](2026-12-12-arm-guest-step-emul.md) 补上。
  这和 [hv053a](2026-12-02-hv053a-x86-pio-vuart-design.md) 记下的 x86 单步 #DB 缺口同类；
  代码里在 `vmexit.c` 的调试分支有 `shortcut:` 注释，有 guest 单步越过陷入指令的需求时再做（照 KVM `kvm_incr_pc`）。
  > 已由 [单步越过 EL2 模拟的指令](2026-12-12-arm-guest-step-emul.md) 补上（`guest_skip_insn` 清 SS）。
- 断点超过 6 个或观察点超过 4 个的 CPU（qemu virt 的 cortex-a72/a76、RK3588 的 A76/A55 都不是）：多出的对既不切换
  也不清零，复位值 UNKNOWN，一旦是启用状态，就会在看不见它的 guest 里触发；带上下文比较的断点也落在 6 个以外。
  见 `id_filter.c` 的 shortcut 注释：有这样的目标 CPU 时，每个 pCPU 初始化时清零多出的对，或提高上限。
- guest 的断点/观察点在 hypervisor 把 SMC 转给 OP-TEE 时仍在硬件里。能不能在安全世界触发取决于固件把
  MDCR_EL3.SDD 置 1（TF-A 默认置 1）。上板跑 OP-TEE 之前要确认 RK3588 固件的 SDD。
- 每次陷入的写入都重写全部 22 个寄存器，KVM 只在 guest 正在调试时才恢复。10 ms 时间片下开销可以忽略；
  RK3588 数据变差时再改成按需。

## 关卡② 修正（2026-12-12）

- `vmexit.c` 补了单步的 `shortcut:` 注释；`id_filter.c` 的 shortcut 写明多出的对不切换、不清零的风险。
- MDSCR_EL1 可写位加上 TDCC：Linux 的 `__cpu_setup` 置它，让 EL0 的 DCC 访问在 guest EL1 里 UNDEF，
  而不是落到 EL2 默认分支打日志。
- `vdebug_restore` 去掉 fallthrough 的 switch，改成逐对的 if（ACRN C-ST-06）；字段位置和 OSLK 位改成 `vdebug.h` 里的常量。
- feat 提交自己就能编译、通过 host 测试（id_filter 测试与它的 `-I` 移进 feat 提交）。
- QEMU 9.2.4 的 `debug_helper.c` 判断 OS lock 时看的是 OSLSR 的 bit0（OSLM[0]）而不是 OSLK，
  所以"去掉物理 OSLAR 清零"的变异在 QEMU 上存活，只能上板验证。
- 不实现 DCC、claim tag、外部调试器接口，不实现 host 对 guest 的调试（KVM 的 guest debug）。
