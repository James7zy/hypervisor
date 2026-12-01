# HV-040：EL1 物理 timer（CNTP）纳入 vCPU 上下文

> 2026-12-01。设计见 [spec](../superpowers/specs/2026-12-01-hv040-cntp-isolation-design.md)，
> 结果见[切片报告](../reports/2026-12-01-hv040-cntp-isolation.md)。

## 做了什么

- `struct vcpu_arch` 末尾新增 `cntp_ctl` / `cntp_cval`。
- `vcpu_arch_put`、`vcpu_arch_block` 保存；`vcpu_arch_resume` 写回；`vcpu_arch_reset`
  与 fresh `vcpu_arch_load` 清零（关闭）并写回。
- `test-qemu-xvm` 两边各戳记自己的 CNTP；VM1 fresh load 必须读到 0，轮转后各自读回
  自己的值，且都收不到 PPI 30。

## 为什么这样做

- `CNTHCTL_EL2 = 0x3` 让 guest 不陷入地访问 CNTP_*，这两个寄存器就是 vCPU 状态。
  EL2 自用 CNTHP（PPI 26），不和 guest 争用 CNTP。
- 照搬 cntv 的 eager 保存恢复：每次切换多 2 次读 + 2 次写，比陷入模拟简单得多。
- put 不置 IMASK：EL2 从不使能物理 PPI 30，到期不会打断任何 vCPU。

## 用法

guest 可以照常把 CNTP 当作只用于轮询的私有 timer。CNTP 中断目前不转发给 guest，
需要时见 HV-008（H-116）。
