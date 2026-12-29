# HV-040：Guest EL1 物理 timer（CNTP）跨 VM 隔离

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-201](https://linear.app/jamestam/issue/H-201)。批次 HV-Isolation-MultiArch（时间盒至 2026-12-21）。
> ARM 专属缺陷，AMD/Intel 不适用。

## 问题

`vtimer_init()` 写 `CNTHCTL_EL2 = 0x3`（EL1PCTEN | EL1PCEN），guest 可以不陷入地读写
`CNTP_CTL_EL0` / `CNTP_CVAL_EL0`。这两个寄存器不在 vCPU 上下文里：两个 vCPU 共享一个
pCPU 时，后上来的 vCPU 直接看到前一个 vCPU（可能属于另一个 VM）写的值，也会把它改掉。

现状核对（预读结论）：

- EL2 自己用 CNTHP（PPI 26），不用 CNTP，所以 CNTP 完全属于 guest。
- 物理 PPI 30 从未在重分发器上使能，EL2 也不转发它。guest 收不到 CNTP 中断，只会
  通过寄存器值互相影响：信息泄露（对方的 deadline）和状态被改写。

## 设计

沿用 vtimer（cntv）的 eager 风格（ADR-0020 同一取舍），把 `cntp_ctl` / `cntp_cval`
放进 `struct vcpu_arch`：

| 位置 | 动作 |
|---|---|
| `vcpu_arch_reset` / `vcpu_arch_load`（fresh） | 影子清零（CTL=0：关闭），load 写回寄存器 |
| `vcpu_arch_put`、`vcpu_arch_block` | 保存 CVAL、CTL |
| `vcpu_arch_resume` | 写回 CVAL、CTL |

```mermaid
sequenceDiagram
    participant A as VM0 vCPU0（pCPU0）
    participant H as EL2
    participant B as VM1 vCPU1（pCPU0）
    A->>A: 写 CNTP_CVAL/CTL
    A->>H: wfi / 时间片到期
    H->>H: put/block：保存 A 的 CNTP
    H->>B: load（清零）或 resume（写回 B 的 CNTP）
    B->>B: 读到自己的值
    B->>H: wfi
    H->>A: resume：写回 A 的 CNTP
```

- put 不额外置 IMASK：PPI 30 在物理 GIC 上未使能，到期也不会打断任何人；下一个 vCPU
  的 load/resume 会覆盖寄存器。
- 新字段追加在 `struct vcpu_arch` 末尾，不进 asm 可见前缀；`check_offsets_target.c`
  的 generic-tail pin（`state`、`launched`）随之移动 16 字节。
- 选用模式：沿用既有的 put/resume 钩子（Template Method 形态的上下文切换骨架），不新增
  抽象；放弃备选方案“清 EL1PCEN 后陷入模拟”：要新写 trap 模拟和 PPI 30 注入，改动大，
  而 guest 目前不靠 CNTP 中断。

## 不做

- CNTP 中断转发（PPI 30 → vGIC）。guest（Linux）用虚拟 timer；需要物理 timer 中断的
  guest 出现时再做，触发条件写在 HV-008（H-116）。
- CNTPOFF / ECV（QEMU virt cortex-a72 是 v8.0，无此特性）。
- 显式关闭物理 PPI 30：本设计依赖它从复位起就未使能，EL2 从不写 ICENABLER0 清它。
  QEMU 成立；RK3588 若固件留着使能，到期未屏蔽的 CNTP 会在该 pCPU 上形成中断风暴。
  记为已知缺口，随 XL-007（RK3588 bring-up，H-175）核实。
- CNTP 不作为唤醒源：在 WFI 里等 CNTP 中断的 guest 不会被唤醒（同 PPI 30 不转发）。
  2026-12-29 订正：PPI 30 已使能时，CNTP 到期会结束 WFI 和 CPU_SUSPEND；中断本身仍不转发（[arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md)）。

## 验收

- 扩展 `test-qemu-xvm`（VM0 v0 与 VM1 v1 共享 pCPU0）：
  1. VM0 v0 设置 CNTP（CVAL 为 VM0 专属值、ENABLE=1、未屏蔽、deadline 已过）后，
     VM1 v1 首次 load 时读到 CTL 低两位与 CVAL 都为 0；
  2. 两边各自戳记不同的 CNTP 值，8 轮轮转后都读回自己的值；
  3. 两边都没有收到 PPI 30。注意 EL2 没有任何路径会注入 vINTID 30，计数检查本身不会
     失败；真正的守护是场景能跑完：一旦物理 PPI 30 被使能，VM0 已到期、未屏蔽的 CNTP
     会让 EL2 的未知 INTID 分支反复触发，场景超时（关卡②评审结论）。
- `make test`、`make test-linux` 全绿。
- **可能的假阳性**：只在同一 vCPU 内读回自己的值证明不了隔离（没有切换就没有残留）。
  用例 1 依赖 VM0 先在 pCPU0 写、VM1 后在 pCPU0 fresh load；用例 2 在跨 VM 轮转之后检查。
  CTL 的 ISTATUS（bit 2）只读且在 ENABLE=0 时 UNKNOWN，所以只比较低两位。
