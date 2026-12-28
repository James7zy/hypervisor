# HV-038：ARM 寄存器访问加固（RAS 错误记录、系统寄存器 trace、AMU 陷入）

**状态**：实现完成，待关卡② 审查（2026-12-05）。
**架构覆盖**：ARM（`arch/arm64`）。不碰 common、DM、x86。
**时间盒**：4 小时（12-05）。实际在时间盒内完成，剩余项见“已知缺口”。
**来源**：HV-009 陷入减法 spec（`2026-12-03-hv009-trap-reduction-design.md`）的已知缺口
“ID 隐藏只约束守规矩的 guest”里的 `HCR_EL2.TERR`、`CPTR_EL2.TTA`、`CPTR_EL2.TAM` 三项。

## 问题

HV-009 把 AMU、系统寄存器 trace 在 ID 寄存器里报告为未实现，但对应的陷入位全是 0：

| 位 | 管的寄存器 | 改动前 |
|---|---|---|
| `HCR_EL2.TERR`（bit 36） | `ERRIDR_EL1`、`ERRSELR_EL1`、`ERX*_EL1`（RAS 错误记录） | 未置位，guest 直接读写 |
| `CPTR_EL2.TTA`（bit 20，E2H=0） | `TRC*`（Op0=2、Op1=1） | 未置位 |
| `CPTR_EL2.TAM`（bit 30） | `AMCR_EL0`、`AMEVCNTR*` 等（Op0=3、Op1=3、CRn=13） | 未置位 |

这些寄存器都是整个 PE（ERR* 甚至是整个节点）共享的，EL2 不按 VM 切换。恶意 guest 不看 ID，
直接访问，就能读到别的 VM 留下的错误记录、计数器，或者改写全局的 trace / AMU / 错误记录配置。

## 范围（开工时锁定）

做：
- 三个陷入位置上，陷入后的访问按下文“语义选择”处理。
- 新 SVM 场景 `regtrap`：guest 不看 ID，直接访问；结果符合所选语义，hypervisor 不崩。
- `make test-linux` 不回归。

不做（票面排除）：RAS 的 SError 处理（真机上决定）；这些寄存器的按 vCPU 切换。

## 语义选择：读作 0、写丢弃（RAZ/WI），不注入 UNDEF

三类寄存器陷入后都落进 `handle_sysreg_trap` 已有的默认分支：读作 0、写丢弃、打印一行
`[hv] EC=0x18 unhandled sysreg ...`。调试寄存器和 PMU 现在就是这样处理的。

理由：

1. **ERR* 必须是 RAZ/WI。** `ID_AA64PFR0_EL1.RAS` 没有隐藏（隐藏它会改变 Linux 的 SError 路径，
   票面排除）。guest 看到 RAS 存在，`ERRIDR_EL1` 在架构上就必须可读；注入 UNDEF 是架构上不存在的
   组合。读作 0 即 `ERRIDR_EL1.NUM=0`：没有可经系统寄存器访问的错误记录，这是合法的实现。KVM 同样
   对 ERR* 用 `trap_raz_wi`（`arch/arm64/kvm/sys_regs.c`）。
2. **trace 与 AMU 与现有先例一致。** PMU 就是“ID 隐藏 + `MDCR_EL2.TPM` 陷入 + RAZ/WI”。同一类问题
   用同一个处理，不为两类寄存器新增一条 UNDEF 注入路径。
3. **Linux 不受影响。** ID 说没有时，Linux 不会访问这些寄存器（Linux 6.12 源码核对）：
   - AMU：`cpu_amu_enable` 由 `ID_AA64PFR0_EL1.AMU` 的 capability 控制，`topology.c` 读计数器也在其后；
   - trace：ETM4x / ETE 驱动靠设备树节点（`arm,coresight-etm4x-sysreg`、`arm,embedded-trace-extension`）
     探测，guest 的 DTB 里没有；
   - ERR*：只有 KVM 里用到。
   所以两种语义对守规矩的 guest 没有可见差别，只影响恶意或有 bug 的 guest。
4. **隔离目标两种语义都满足**：读不到别的 VM 的状态，也改不了全局状态。
5. **可测**：默认分支已经被调试寄存器路径反复跑过；UNDEF 注入是新代码，在 QEMU 上又测不到
   （trace、AMU 在 QEMU 里根本不存在，见下文），等于写一段不会被执行的安全路径。

代价与差异：KVM 对 AMU（`undef_access`）、`TRFCR_EL1` 和其余未列出的 trace 寄存器注入 UNDEF，
真机上缺这些特性的 CPU 也是 UNDEF。我们的 RAZ/WI 与“ID 说不存在”不完全一致：探测的 guest 读到 0 而
不是异常。这不泄漏信息，也不改变状态。以后如果出现依赖 UNDEF 探测的 guest，再加一个 EL1 UNDEF
注入（写 `ESR_EL1`/`ELR_EL1`/`SPSR_EL1`，跳 `VBAR_EL1` + 0x200/0x400），改动只在默认分支里。

## 设定位置

| 位 | 设在哪 | 条件 |
|---|---|---|
| `TERR` | `vcpu_arch_reset`（`guest/vm.c`），在 `HCR_EL2_GUEST_BASE` 之后 | 只在 `ID_AA64PFR0_EL1.RAS != 0` 时：没有 FEAT_RAS 时这一位是 RES0。与 KVM `vcpu_set_hcr` 相同 |
| `TTA`、`TAM` | `CPTR_EL2_INIT`（`sysreg.h`），`cpu_arch_init` 与 `secondary_main` 都写这一个值 | 无条件，与 KVM nVHE `__activate_cptr_traps` 相同 |

- `HCR_EL2_GUEST_BASE` 的 `_Static_assert` 不变，`TERR` 不进 base：它依赖运行时的 ID。
- `vpsci.c` 的 CPU_ON 复制 vCPU0 的 `hcr_el2`，`TERR` 随之带过去；`vm_restart` 重新走 `vcpu_arch_reset`。
- `CPTR_EL2` 是静态值（EL1 只跑 guest，不需要 KVM 那样在进出 guest 时切换）。原来的字面量
  `0x33FF` 在两处重复，现在收成 `CPTR_EL2_INIT`，并用 `_Static_assert(== 0x401033FF)` 钉住。
- E2H=0 时 `TTA` 也陷入 EL2 自己的 trace 寄存器访问。EL2 不访问 trace；以后 EL2 要用 trace 时须先处理这一位。
- 默认分支的译码不看 Op0/Op1（`ICC_*` 的 `enc` 只含 CRn/CRm/Op2）。核对过不会撞上：trace 只用 CRn 0–7
  且没有 CRn=4 的寄存器，AMU 是 CRn=13，ERR* 是 CRn=5，都不会被当成 `ICC_PMR/CTLR/RPR/SGI*R`。

```mermaid
sequenceDiagram
    autonumber
    participant G as guest EL1（不看 ID）
    participant HW as PE（HCR_EL2.TERR / CPTR_EL2.TTA,TAM）
    participant X as handle_exit（vmexit.c）
    participant S as handle_sysreg_trap 默认分支
    G->>HW: mrs x0, ERRIDR_EL1（或 TRC* / AM*）
    HW->>X: 同步异常到 EL2，EC=0x18，ISS=Op0/Op1/CRn/CRm/Op2/Rt/方向
    X->>S: handle_sysreg_trap(regs, esr)
    S->>S: 不是 ID 组、不是 ICC_*：printk "[hv] EC=0x18 unhandled sysreg ... rd"
    S->>S: 读：x[Rt] = 0；写：丢弃
    S-->>X: ELR_EL2 += 4
    X-->>G: eret，guest 读到 0，物理寄存器未被访问
```

```mermaid
classDiagram
    class sysreg_h {
        HCR_EL2_TERR
        CPTR_EL2_TTA
        CPTR_EL2_TAM
        CPTR_EL2_INIT = 0x401033FF
    }
    class cpu_c {
        cpu_arch_init()
    }
    class secondary_c {
        secondary_main()
    }
    class vm_c {
        vcpu_arch_reset(v, cfg)
    }
    class vmexit_c {
        handle_exit(regs, esr)
        handle_sysreg_trap(regs, esr)
    }
    class id_filter_c {
        id_reg_filter(enc, v)
    }
    cpu_c ..> sysreg_h : 写 CPTR_EL2_INIT（pCPU0）
    secondary_c ..> sysreg_h : 写 CPTR_EL2_INIT（pCPU1..n）
    vm_c ..> sysreg_h : RAS 存在时 hcr_el2 |= TERR
    vmexit_c ..> id_filter_c : ID 组读（HV-009）
    vmexit_c : 默认分支 = RAZ/WI + 日志
```

## GoF 设计模式检查

- **复用**：`handle_sysreg_trap` 的 `switch` 加默认分支，本身就是表驱动的分派（Command 的退化形式）。
  三类新陷入全部落进已有的默认处理，不加新分支。
- **复用**：`MDCR_EL2_INIT` 的做法（一个宏，所有 pCPU 写同一个值）用到 `CPTR_EL2_INIT`。
- **放弃**：按寄存器的描述符表（KVM `sys_reg_desc` 那样的 Strategy 表，每项一个 access 函数）。我们只有
  “RAZ/WI”一种行为，表里每一项都会指向同一个函数，是没有收益的间接层。
- **放弃**：UNDEF 注入的独立“异常注入器”。理由见“语义选择”。

## 与参考实现的差异

| | KVM（Linux 6.12） | xvisor | ACRN（x86） | 本项目 |
|---|---|---|---|---|
| ERR* | 有 RAS 时置 `TERR`，`trap_raz_wi` | 定义了 `HCR_TERR`，不置位 | 不适用（MCA 走 MSR） | 有 RAS 时置 `TERR`，RAZ/WI |
| trace | nVHE 无条件置 `TTA`；`TRFCR_EL1` 及未列出的寄存器注入 UNDEF | 置 `CPTR_TTA`；未处理的 sysreg 返回失败，vCPU 被停 | 不适用 | 无条件置 `TTA`，RAZ/WI |
| AMU | 无条件置 `TAM`，`undef_access` | 不置 | 不适用 | 无条件置 `TAM`，RAZ/WI |
| ID | 隐藏 AMU、trace | 不过滤 | CPUID 过滤，未支持的 MSR 注入 #GP | HV-009 隐藏 AMU、trace，RAS 照报 |

ACRN 的对应做法是“CPUID 隐藏 + MSR 位图拦截 + 注入 #GP”，即 UNDEF 一派；我们在 trace / AMU 上与 KVM、
ACRN 的差异就是 UNDEF 与 RAZ/WI 之差，取舍理由见上文。

## ACRN C 编码指南

新代码只有两个宏、一个 `_Static_assert` 和一个 `if`：无符号常量带 `ULL` 后缀，比较写成 `!= 0ULL`，`if`
体只有一条语句（沿用 `vcpu_arch_run` 的写法）。没有需要登记的例外。

## QEMU 能测到什么

QEMU 9.2.4 源码（`target/arm/helper.c`、`tcg/cpu64.c`）核对结果：

| 位 | QEMU 实现 | 能否在门禁里观察 |
|---|---|---|
| `TERR` | 有 FEAT_RAS 的型号（`cortex-a76`、`neoverse-n1`、`max`）只实现 `ERRIDR_EL1`（常量 0），`access_terr` 检查 `HCR_EL2.TERR`；`ERRSELR`/`ERX*` 不实现，访问在 EL1 直接 UNDEF | 能，仅 `ERRIDR_EL1` 的读 |
| `TTA` | 不实现任何 trace 系统寄存器（`TRFCR` 也是 TODO） | 不能：访问在 EL1 UNDEF，先于任何 EL2 陷入检查 |
| `TAM` | 不实现 FEAT_AMUv1 | 不能，同上 |

`cortex-a72`（门禁默认型号）三项都没有：`TERR` 被 `hcr_write` 的 `valid_mask` 丢掉，`vcpu_arch_reset` 也
不会置它（RAS=0）。

## 验证

- **新场景 `regtrap`**（`make test-qemu-regtrap`，接入 `make test`）：`-cpu cortex-a76`（`QEMU_EXTRA_ARGS`，
  后出现的 `-cpu` 生效）。
  1. guest 读 `ID_AA64PFR0_EL1.RAS`，必须非 0：证明型号确实有 RAS，`ERRIDR_EL1` 存在。
  2. guest 读 `ERRIDR_EL1`：必须读到 0，并且串口上必须有 `[hv] EC=0x18 unhandled sysreg cpu0 S3_0_C5_C3_0 rd`。
     QEMU 自己的 `ERRIDR_EL1` 也是 0，所以“陷入过”只能靠这一行 hypervisor 日志区分。
  3. `SVM HVC: done`：hypervisor 没有崩，guest 继续执行。
- **变异**：
  - 去掉 `vcpu_arch_reset` 里置 `TERR` 的一行：`regtrap` 报 `FAIL: '[hv] EC=0x18 unhandled sysreg cpu0 S3_0_C5_C3_0 rd' not found`。
  - 从 `CPTR_EL2_INIT` 里去掉 `TTA` 或 `TAM`：`_Static_assert` 构建失败（“CPTR_EL2 traps trace and AMU”）。
    QEMU 上没有运行时手段观察这两位，这是唯一的机器检查。
- **`make test-linux`**：Linux 照常两 VM 到 shell；`cortex-a72` 上三位都没有可陷入的寄存器，这一项只证明
  不回归。Linux 不访问这些寄存器的依据是上文的源码核对，不是运行观察。

## 结果

- `make host-test`、`make`、`make dm`、`make -s dm-x86`、`make test`（4 项静态检查 + 40 个 QEMU 场景，含 `regtrap`）、
  `make test-linux` 全部 rc=0。`make test` 日志里唯一的 FAIL 行是 pause-fault 有意的负向 oracle。
- `make test-linux` transcript 里的陷入日志只有调试寄存器：`MDSCR_EL1`、`OSLAR_EL1`、`OSDLR_EL1` 写各 16 行（gate 现在
  比 HV-009 时多启动几次 Linux）。没有 ERR*（`S3_0_C5_*`）、trace（`S2_1_*`）、AMU（`S3_3_C13_*`）的行。
- 只改 `arch/arm64` 和 ARM 测试，未碰 common、DM、x86：x86 的 QEMU 门禁（SVM 与 VMX）没有跑。

## 已知缺口

- **trace / AMU 的运行时验证**：QEMU 不实现，只有静态断言。真机 bring-up（XL-007）上：RK3588 的 A76/A55
  都有 RAS，`regtrap` 的 ERR* 部分可以直接跑；有 AMU / 系统寄存器 trace 的核（A77 以后）再补运行时检查。
- **`ERRSELR_EL1`/`ERX*` 的陷入**：QEMU 不实现，未观察；真机上它们和 `ERRIDR_EL1` 走同一个 `TERR`、同一个默认分支。
- **AArch32 EL0**：`TTA` 也陷入 AArch32 的 cp14 trace 访问（EC=0x05），`TAM` 陷入 AArch32 的 AMU 访问。它们走
  lower-EL AArch32 向量，现在一律 park 当前 vCPU（HV-041）。guest 里的 32 位用户程序可以借此停掉自己 VM 的
  一个 vCPU，不影响别的 VM。与已有的 AArch32 陷入行为相同，不在本片。
- **日志洪泛**：默认分支每次访问打印一行，恶意 guest 可以刷屏。调试寄存器路径已有同样问题，限速另立票。
- **其余未陷入项**：SPE（`MDCR_EL2.TPMS`）、TRBE（`MDCR_EL2.E2TB`）、MPAM（`MPAM2_EL2`）、`TRFCR_EL1`
  （`MDCR_EL2.TTRF`）仍按 HV-009 的已知缺口跟踪。
  > 2026-12-28 补：`TPMS`、`TTRF` 已置位，访问得到 UNDEF；`E2TB` 为 0，TRBE 寄存器本来就陷入。见 [spec](2026-12-28-arm-debug-trace-gaps.md)。
