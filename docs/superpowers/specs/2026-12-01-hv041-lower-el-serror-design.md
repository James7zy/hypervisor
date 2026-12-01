# HV-041：guest SError 与 AArch32 入口只停 vCPU

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-202](https://linear.app/jamestam/issue/H-202)。批次 HV-Isolation-MultiArch（时间盒至 2026-12-21）。
> ARM 专属；x86 的对应问题（triple fault / MCE）随 AMD-Core / Intel-Core。

## 问题

`HCR_EL2.AMO = 1`，guest 引发的物理 SError 进 EL2 的 lower-EL AArch64 SError 槽位
（`hv_vectors + 0x580`）。这个槽位和 4 个 lower-EL AArch32 槽位都指向 `panic_vector`：
打印后 `wfi` 死循环。一个 guest 就能停掉整颗 pCPU，连同上面别的 VM 的 vCPU。这与
ADR-0007 的 vCPU 级 fail-stop（未知 EC、s2 fault 都只 park 当前 vCPU）不一致。

## 设计

```mermaid
flowchart LR
    G["guest（lower EL）"] -->|SError / AArch32 入口| V["hv_vectors 0x580 / 0x600–0x780"]
    V --> E["lower_el_park_entry（asm）：取 ESR/ELR"]
    E --> C["handle_lower_park（C）：计数 + 打印"]
    C --> P["park_current_vcpu：VCPU_EV_OFF + hv_restore"]
    P --> R["本 pCPU 的 run loop 选下一个 vCPU"]
```

- `vectors.S`：lower-EL AArch64 SError 槽位与 4 个 AArch32 槽位改为 `lower_el_park_entry`。
  EL2 自身（current EL）的槽位不变，仍 panic；lower-EL FIQ 不变（Group 0 由 EL2 配置，guest 无法触发）。
- `lower_el_park_entry` 不保存 guest 寄存器：vCPU 被 park，CPU_ON 会重新初始化上下文；只把
  ESR/ELR 交给 C。
- `handle_lower_park()`（`vmexit.c`，与 `park_current_vcpu` 同文件）：按 EC 计数，打印
  `[hv] lower-EL exception: ... vCPU parked`，然后 park。
- 统计：`vcpu_exit_reason` 新增 `VCPU_EXIT_SERROR`（EC 0x2F），shell `stats` 新增 `SERR` 列。
  AArch32 入口的 EC 进 `OTHER`。
- AArch32 槽位在 `HCR_EL2.RW = 1` 下实际不可达（EL1 只能是 AArch64，EL0 用 AArch32 时仍走
  AArch64 槽位），改指向 park 是防御。
- 选用模式：沿用 ADR-0007 的 fail-stop 处理（park 是既有的“状态机事件 + unwind”），不新增抽象；
  放弃“注入 vSError 给 guest”：guest 需要 RAS 处理，QEMU/Linux 当前都用不上，park 与已有
  fault 语义一致。

## 测试方式

QEMU TCG 不模拟物理 SError，guest 没法真的触发。新增 profile `svm_serror`（= `svm_xvm2`
+ `CONFIG_SVM_SERROR`）：EL2 在收到测试专用 HVC `0x8700FFFE` 时写 `ESR_EL2 = 0xBE000000`
（EC 0x2F，SError），然后跳到 `hv_vectors + 0x580`，即真实的 SError 槽位。这样验证的是
向量表接线、C 处理和 park，而不是硬件产生 SError 本身。钩子只在该 profile 编译。

场景 `test-qemu-serror`：VM0 vCPU0 与 VM1 vCPU0 共享 pCPU0（同 s2fault）。VM0 打印横幅后发
测试 HVC；期望 EL2 打印 park 行（含 `serror=1` 计数），随后 VM1（`serror_vm1.c`）在同一 pCPU 上于 +300 ms 打印并跑完：10 ms 时间片下 VM1 若早打印，会在 SError 之前出现，证明不了 pCPU 存活。

## 不做

- 注入 vSError（见上）。
- **异步 SError 的归属**（关卡②评审发现，已知缺口）：EL2 从不解除 PSTATE.A（`head.S` 置
  `daifset #0xF`，运行期只 `daifclr #2`），所以 current-EL SError 槽位实际不可达。在 EL2 期间
  变成 pending 的 SError，会在下一次 `eret` 时落到**下一个**运行的 guest 上：VM0 的 posted write
  引发的 SError，若恰逢时间片切到同 pCPU 的 VM1，会 park VM1；EL2 自身 bug 引起的 SError 也会
  被记到 guest 头上（本片之前是 panic）。QEMU TCG 不产生物理 SError，不可触发。真机修法：退出
  时 `dsb`+`isb` 后短暂解除 A，或用 `esb`（v8.2 RAS）在 vCPU 边界把 SError 收在 EL2。代码里以
  `ponytail:` 注释标注，随 XL-007（RK3588，H-175）处理。
- 真机上 SError 的来源分类（RAS ERR 寄存器）：随 XL-007（RK3588）。

## 验收

- `make test-qemu-serror`：`[hv] lower-EL exception: ... ec=0x2f ... serror=1 ... vCPU parked`、
  `SVM: serror vm1 ran after the SError`、`SVM HVC: done (x1=0x10001)`；禁止 `SVM: serror SURVIVED` 与 `!VEC`。
  （票面写“VM1 触发后 VM0 shell 仍可用”；按 s2fault 的布局镜像为 VM0 触发、VM1 继续，语义相同；
  shell 依赖的是同一个 pCPU 继续调度。）
- host-test：`vcpu_exit_reason(0x2F) == VCPU_EXIT_SERROR`，header 含 `OTHER SERR MMIO`。
- `make test`（新场景入聚合）、`make test-linux` 全绿；`test-qemu-shell` 的 header 检查随之更新。
- **可能的假阳性**：钩子若直接调用 C 处理函数，向量表接线错了也会通过。所以钩子跳到
  `hv_vectors + 0x580` 这个地址本身；旧实现下同一跳转落进 `panic_vector`，打印 `!VEC` 并卡死。
