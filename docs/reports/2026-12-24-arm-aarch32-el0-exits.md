# ARM：64 位 guest 的 EL0 跑 32 位代码时的 VM exit

> 日期：2026-12-24。关联：HV-1（CPU 虚拟化与 VM 管理）。设计见 [spec](../superpowers/specs/2026-12-24-arm-aarch32-el0-exits.md)；
> 调查与 RED 见 `hv-artifacts/rk3588-gates/a32/red/scope.md`。fix `bb07c103`，test `5131a085`，基于 develop `1fdfc329`。
> `5131a085` 取代了 `763f95ce`，只在 `tests/host/data_abort_test.c` 里多了 31 行；D 上和板上的门禁跑的是 `763f95ce`。
> 来源是[外部 abort 报告](2026-12-24-arm-external-abort.md)已知缺口里的「32 位用户程序」一条。

## 背景：只有裸机用例能触发

- guest 内核是 64 位（`HCR_EL2.RW=1`）时，它 EL0 上的 32 位程序陷入 EL2，走的仍是 AArch64 lower-EL 向量（向量按 EL1 的状态选），进 `handle_exit`，不进 `lower_el_park_entry`。
- 但 hypervisor 一直假定 guest 只跑 A64 指令。
- **我们的 Linux 门禁内核（`b18aec3a`）和板上内核（`9afb0a12`）都没有开 `CONFIG_COMPAT`**，VM 里根本跑不了 32 位用户程序。所以下面四个问题在现有 Linux 门禁和板子上都碰不到，只有裸机 guest 用例（`test-qemu-undef`）能触发。
- 能碰到的情形：开了 COMPAT 的 guest 内核（发行版内核基本都开），或者非 Linux 的 guest；32 位程序只要映射了 MMIO（UIO、`/dev/mem`、mmap 出来的 PCI BAR）就会出问题。

## 四个问题（D 上复现）

develop `1fdfc329` 跑 RED 的 undef 场景（`red/develop-undef.log`，cortex-a72 的 EL0 支持 AArch32）：

1. **16 位 T32 的 MMIO 访问多跳 2 字节**：`ldr r1,[r0,#24]` 读 vUART 的 UARTFR（ESR 的 IL=0），EL2 固定跳 4 字节，后面那条 `movs r2,#1` 没执行。悄悄跑错。
2. **IT 块的 ITSTATE 不前进**：`ite eq` 块里的 32 位 `ldreq.w` 被陷入，步长对了，但 ITSTATE 没动。else 槽的 `movne r2,#2` 按 EQ 执行了，IT 块外的 `svc #0` 反而被当成 NE 槽跳过。悄悄跑错。
3. **ISV=0 的 A32/T32 访问被当成 A64 指令解码**：A32 `ldmialt r0,{r1,r5,r10}`（`0xb8900422`）被解码成 A64 的 `ldrsw x2,[x1],#-256`，FAR 恰好对得上，于是照 A64 语义执行：r1 被减了 0x100，r2 被改写，程序继续往下跑。静默数据损坏，最坏的一种。
4. **被陷入的 CP14 访问停掉 vCPU**：`mrc p14,0,r1,c1,c0,0`（DBGDRAR，`MDSCR_EL1.TDCC=0`，`MDCR_EL2.TDRA` 拦截）走 `default:`，打印 `[hv] unexpected exit cpu0 EC=0x5 ESR=0x17e00421 ELR=0x402007bc` 后永久停掉 vCPU。

另外，`HSTR_EL2` 从来没有写过，复位值 UNKNOWN。固件如果留下非零位，每个 32 位线程读 TLS（`MRC p15,0,rX,c13,c0,3`）都会以 EC 0x03 陷入 EL2，按问题 4 停掉 vCPU。Linux 自己在 EL2 会清零它，我们没有。

## 现在每一类 exit 怎么处理

只看 AArch32 EL0 能触发的类别（scope.md 第 1 节按我们实际设置的陷入位逐项查过）：

| EC | 来源 | 现在 |
|---|---|---|
| 0x24 数据 abort，ISV=1 | LDR/STR 单寄存器访问 MMIO | 照常模拟或转发；跳过时按 IL 走 2 或 4 字节，T32 推进 ITSTATE |
| 0x24 数据 abort，ISV=0 | LDM/STM、LDRD/STRD 等 | **不再解码**，走已有的同步外部 abort 注入（EC 0x24，向量 0x600） |
| 0x20 取指 abort | 取指落在没有后备的 IPA | 注入外部 abort，与上一片相同 |
| 0x01 WFI/WFE | 被 TWI 陷入的 WFI | 跳过时按 IL 走步长（16 位 T32 WFI 是 2 字节），不做条件检查（同 KVM） |
| 0x03 / 0x04 | MCR/MRC、MCRR/MRRC 访问 CP15 | 条件成立：向 guest 的 EL1 注入 UNDEF；条件不成立：跳过 |
| 0x05 / 0x06 / 0x0C | CP14 的 MCR/MRC、LDC/STC、MRRC | 同上 |
| 0x08 | VMRS 访问 CP10 的 ID 寄存器 | 同上 |
| 0x07、0x11–0x13 | FP/ASIMD 陷入；SVC/HVC/SMC | 仍走 `default:` 停掉。EL0 到不了：TFP 不置；SVC 进 EL1，HVC/SMC 在 EL0 是 UNDEF |

- UNDEF 复用 `inject_undef`：ESR_EL1 是 EC 0、IL 照陷入值；进 EL1 的 lower-EL AArch32 同步向量（VBAR_EL1 + 0x600）；ELR_EL1 指向那条指令，SPSR_EL1 是出错前的 AArch32 User 状态。
- 不模拟任何 AArch32 寄存器。例如 DBGDRAR 在 A64 路径上读作 0，AArch32 EL0 上则是 UNDEF。这和真实硬件不同，但不会停掉 vCPU。
- 不打日志：EL0 可以无限次触发。

## 跳过与条件检查

**`guest_skip_insn(regs, esr)`**（`arch/vm.h`），照 KVM 的 `kvm_skip_instr32`：

- A64 和 A32：前进 4 字节，PSTATE 不动。AArch64 里与 ITSTATE 同位置的那几位是 TCO、BTYPE、SSBS，不能碰。2026-12-28 订正：BTYPE 要清零，只有间接跳转才会置它；TCO、SSBS 仍不动（[spec](../superpowers/specs/2026-12-28-trap-fuzz.md)）。
- T32：IL=1 前进 4 字节，IL=0 前进 2 字节；在 IT 块里时按 ITAdvance 推进 ITSTATE：基础条件 IT[7:5] 保留，IT[4:0] 左移一位，IT[2:0] 为 0（块的最后一条）时整体清零。ITSTATE 是 PSTATE[26:25]（IT[1:0]）和 [15:10]（IT[7:2]）。
- 一律清 SS：单步的 guest 在这条指令之后立即拿到单步异常。
- 所有调用点都传自己那次 exit 的 ESR（原来 13 处，加上新的 CP 分支共 14 处）。

**转发给 Service VM 的访问**：完成在以后，由 Service VM 的 hypercall 触发，那时的 ESR_EL2 已不是这次访问的。所以发布请求时把 ESR 存进 `vcpu_arch.io_esr`，`vcpu_arch_io_complete` 用它决定步长。
vCPU 复位和停止都会清掉等待状态，没有等待者的完成会被拒绝，所以存下的 ESR 不会用在另一条指令上。

**`guest_cond_pass(esr, spsr)`**，照 KVM 的 `kvm_condition_valid32`：

- 一条没通过条件检查的 AArch32 指令是否仍陷入 EL2，是 IMPLEMENTATION DEFINED。必须保证的是它没有效果：PC 和 ITSTATE 正确前进，不注入异常。
- 只对 EC 0x03–0x08 和 0x0C 判断；其他 exit 一律视为通过（它们 ISS 的那几位是别的意思）。
- CV=1 时用 ESR 的 COND（[23:20]）；CV=0 时用 IT 块的条件 IT[7:4]，不在 IT 块里视为通过。
- 用 KVM 的 `cc_map` 表按 NZCV 查；COND=0xF 视为不通过（同 KVM）。
- QEMU 在翻译阶段就做了条件跳过，条件不成立的 MRC 根本不陷入（develop 上这一步也通过）。
- **RK3588 的 A55 会陷入条件不成立的 MRC**，和 QEMU 不同（~~推断~~ 2026-12-24 补：已在板上坐实，见下面「门禁」）。所以这个条件检查在真实硬件上是需要的：develop 在那里会停掉 vCPU。

```mermaid
flowchart TD
    A["AArch32 EL0 的 exit<br/>（走 AArch64 lower-EL 向量）"] --> B{"ESR.EC"}
    B -->|"0x24，ISV=0"| SEA["不解码：注入同步外部 abort"]
    B -->|"0x24，ISV=1 / 0x01 WFx"| EMU["模拟、转发或 WFx 处理"]
    EMU --> SK["guest_skip_insn(regs, esr)"]
    B -->|"0x03–0x06、0x08、0x0C"| C{"guest_cond_pass？"}
    C -->|通过| U["inject_undef：EC 0，向量 0x600"]
    C -->|不通过| SK
    SK --> T{"T32？"}
    T -->|否| S4["+4，PSTATE 不动"]
    T -->|是| S2["IL=0：+2；IL=1：+4<br/>IT 块里推进 ITSTATE"]
    B -->|"0x07、0x11–0x13、其他"| P["default：停掉 vCPU"]
```

## HSTR_EL2

每个 pCPU 启动时在写 `MDCR_EL2` 之后写 `HSTR_EL2 = 0`（`cpu_arch_init` 与 `secondary_main`），不再依赖固件留下的值。板上的实际值没有打印过。

## 测试（`5131a085`）

- **host 测试**（`tests/host/data_abort_test.c`）：
  - 跳过：A64 和 A32 都是 4 字节，不管 PSTATE 第 25–26、10–15 位是什么、IL 是什么；T32 按 IL 走 2 或 4；SS 被清；
  - IT 块：ITE EQ、ITE GT、ITTTT EQ 三种 ITAdvance，基础条件保留，最后一条之后清零；
  - 条件：EC 0x03–0x06、0x08、0x0C 的每个 COND 对 16 种 NZCV，与参考实现逐一比对；CV=0 时用 IT 块的条件；其他 exit 一律通过；
  - 从 AArch32 来的 ISV=0 abort 永不按 A64 解码（A32 `0xb8900422` 和 T32 各一例）；
  - 转发的访问存下自己的 ESR，供完成时跳过；
  - data abort 的 fixture 改为带 IL：所有 A64 abort 都有 IL，ISV=0 时它是 RES1；原来 IL=0 的 fixture 在修复后会被当成 16 位指令。
  - `5131a085` 比 `763f95ce` 多的 31 行：转发一个 16 位 T32 访问时存下的是它自己那份 IL=0 的 ESR；ITSTATE 的两个边界（IT 0x06 → 0x0C，IT[1] 清掉；IT 0x14 → 0x08，IT[4] 属于槽位而不是基础条件）；COND 0xF 视为不通过；同一条读作为 16 位 T32 时走 2 字节。
  - `data_abort_test` 3708 条断言，0 失败（`green/host-test-r2.log`）。
- **QEMU 场景 `test-qemu-undef`**（`tests/svm/cases/undef.c`、`expect/undef.txt` 新增 7 行）：
  - 向量表的 0x600 项跳到 `a32_sync`；`a32_run(pc, spsr, r)` 用 eret 进 EL0，返回时把 r0–r3 写回。A32/T32 指令是手工编码的（A64 工具链没有 A32 汇编器）；
  - 16 位 T32 读 vUART：EL2 走 2 字节，下一条指令执行了；
  - ITE 块里的读：ITSTATE 前进，else 槽被跳过；
  - A32 LDM 读 vUART：外部 abort，EC 0x24，ELR_EL1 指向它，FAR_EL1 是该地址，寄存器不被改动；
  - 条件不成立的 MRC：没有效果；
  - 被陷入的 DBGDRAR MRC：EL1 收到 UNDEF，EC 0、IL=1，ELR_EL1 指向它，SPSR_EL1 是 AArch32 User。
- develop 上：host 测试编译失败（函数签名不对、`guest_cond_pass` 未定义）；undef 场景 7 条里 6 条 FAIL，条件不成立的那一步在 QEMU 上本来就通过。

## 门禁

### D 上的 QEMU

fix `bb07c103`，test `763f95ce`（`rk3588-gates/a32/gate/sum`）。`5131a085` 只多了 host 测试，它的 host-test 与静态检查在 `green/host-test-r2.log`、`checks-r2.log`。

| 项目 | 提交 | 次数 | 结果 |
|---|---|---|---|
| `make host-test` | `763f95ce` | 1 | rc=0，98 条 PASS；`data_abort_test` 3685 条断言，0 失败 |
| `make host-test` | `5131a085` | 1 | 通过；`data_abort_test` 3708 条断言，0 失败 |
| 静态检查（arch boundary、结构体偏移、交叉编译偏移） | `5131a085` | 1 | 通过 |
| `check_*_test.sh` 3 项、`check_s2perm_output_test`、5 个测试脚本自检、`vmx_controller_test` | `763f95ce` | 各 1 | 都是 rc=0 |
| `make test` | `763f95ce` | 1 | rc=0（701 s），58 项 ALL PASS；`FAILED=4` 和 1 条 quiescence FAIL 与上一片相同；undef 场景第 8–12 步全部 PASS |
| `make test-linux` | `763f95ce` | 2 | 都是 rc=0（363 s、337 s），`Linux XVM PASS` |
| `make test-soak` | `763f95ce` | 1 | rc=0，`SOAK PASS seconds=1801` |
| OP-TEE `dm_tee` | `763f95ce` | 1 | rc=0，`dm_tee: PASS` |

- **x86 没有跑**：develop `1fdfc329` 和 `763f95ce` 构建出的 x86 hypervisor ELF（Linux profile、`svm_x86`、`svm_x86_pt`、`svm_x86_wx`）和全部 26 个 guest bin 逐字节相同，`arch/x86`、`common`、`include`、`dm`、`devicemodel`、`tests/x86` 下没有改动。

### RK3588

ROC-RK3588-RT，2 次上电，跑的是 `763f95ce`（`rk3588-gates/a32/board/sum`）。

| 项目 | 次数 | 结果 |
|---|---|---|
| Linux 回归（`hv-boot-linux.py`，linux_smmu，hypervisor `29b9d49d`） | 1 | 通过：rc=0，`both VMs answered`，回收、PMU、外部 abort 各步都正常 |
| 裸机 undef 场景（hypervisor `80469041`，`svm-undef` `2724b00d`，vCPU 在 Cortex-A55 上） | 1 | 只能部分使用，见下 |

- ~~**裸机场景只能部分使用**：场景的通过/失败计数器在 `.bss` 里，没有任何代码清零它，而板上 DRAM 不是零，所以凡是用到这些计数器的检查都打印了 `CHECK FAILED`。这是测试场景的缺陷，不是 hypervisor 的。~~ 2026-12-24 补：`.bss` 现在全零地放在镜像里，下一片在板上重跑了这个场景：期望的 37 行全部出现，0 条 `CHECK FAILED`，第 4–15 步都有效（[MMIO 访问宽度报告](2026-12-24-arm-mmio-access-width.md)）。bsszero 变体因此不再需要，没有跑。
  一个清零计数器的变体已经构建（`svm-undef-board-bsszero.bin`），但没有跑；它放进下一片的上板运行。
  - 场景里 QEMU virt 的 PL011 地址在板上没有映射，所以临时副本改用板上的 vUART 地址（`svm-undef-board.diff`），没有省掉任何步骤。
- **它确实说明了的两点**：
  - A55 对 16 位 T32 访问报 IL=0：第 8 步通过（`T32: a 16-bit load: EL2 stepped 2 bytes, the next instruction ran`）。
  - A55 **会**陷入条件不成立的 MRC，和 QEMU 不同。这一点只依据 exit 计数（`OTHER` = 2），**是推断，没有直接核对**。
    > 2026-12-24 补：已坐实。下一片在板上重跑时 `OTHER` 又是 2，其余 exit 都对得上各自的步骤（SYS 3、DABT 3017、IABT 1、HVC 1），而能产生 `OTHER` 的只有第 11 步（条件不成立的 MRC）和第 12 步（被陷入的 MRC）：所以第 11 步的 MRC 确实陷入了，并且被跳过（`A32: a condition-failed MRC is a no-op`）（[MMIO 访问宽度报告](2026-12-24-arm-mmio-access-width.md)）。它意味着条件检查在真实硬件上是需要的：develop 在那里会停掉 vCPU。
- **没有测**：A76 核；板上 `HSTR_EL2` 的值。

## 已知缺口

- **不模拟 CP14/CP15**：被陷入的 AArch32 寄存器访问一律 UNDEF，不像 A64 路径那样读作 0、写丢弃。
- **AArch32 EL1 不支持**：`HCR_EL2.RW` 固定为 1；32 位内核的 guest 跑不了，lower-EL AArch32 向量槽仍然停掉 vCPU。
- **EC 0x07 不处理**：FP/ASIMD 陷入仍走 `default:` 停掉；今天 `CPTR_EL2.TFP` 不置，到不了。
- ~~**有符号和窄宽度的 MMIO 读写没有扩展或截断**：ISV=1 的读直接 `regs->x[srt] = data`，不看 SSE/SF，所以 `ldrsb/ldrsh/ldrsw`（A64）和 LDRSB/LDRSH（AArch32）读模拟或转发的 MMIO 拿到的是零扩展值；写的时候也把整个 `regs->x[srt]` 交给设备，而从 AArch32 进来时 x0–x14 的高 32 位是 UNKNOWN。这是下一片。~~ 2026-12-24 补：已修，三条读路径和三条写路径共用 `width_mask` / `load_value`，AArch32 的访问 SF=0，LDRSB/LDRSH 扩展到 32 位（[MMIO 访问宽度报告](2026-12-24-arm-mmio-access-width.md)）。
- **没有 COMPAT 的门禁内核**：Linux 门禁和板上 Linux 都覆盖不到 32 位用户程序，只有裸机用例。
- ~~**转发访问完成时的跳过没有 host 测试**：测试只核对了发布时存下的 ESR，没有测 `vcpu_arch_io_complete` 用它跳过的那一步；下一片会重写这条路径。~~ 2026-12-24 补：`vcpu_arch_io_complete` 移到 `data_abort_mmio.c`，host 测试直接调用它，钉住了 ITE 块里 16 位 T32 ldrh 的 ELR+2、ITSTATE 推进和第二次应答无效（[MMIO 访问宽度报告](2026-12-24-arm-mmio-access-width.md)）。
- ~~**`HACR_EL2` 从来没有写过**，和原来的 `HSTR_EL2` 一样依赖复位值。~~ 2026-12-25 补：每个 pCPU 启动时与 `ACTLR_EL2` 一起写 0（`IMPDEF_EL2_INIT()`）；板上固件留下的值本来就是 0（[spec](../superpowers/specs/2026-12-25-arm-impdef-sysregs.md)）。
- **注入的异常不从 AArch32 带上 PSTATE.DIT**。
- ~~**undef 场景不清零自己的 `.bss`**：QEMU 上 RAM 是零所以看不出来，板上因此大部分检查失败（见「门禁」）。~~ 2026-12-24 补：`tests/svm/svm.lds` 让 `.bin` 带上全零的 `.bss`，所有用它的裸机镜像都不再依赖装载处的 RAM 内容（[MMIO 访问宽度报告](2026-12-24-arm-mmio-access-width.md)）。
