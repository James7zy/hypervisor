# H-179 尝试 1：vtimer PPI 同步

> 2026-11-28。修复提交 `34b112a`（未合入）。报告见
> [切片报告](../reports/2026-11-28-hv179-vtimer-ppi-sync.md)。

## 做了什么

- 共享 pCPU 上，guest 的 vtimer PPI 27 使能是 per-vCPU（`g_vgicr` 的
  `isenabler0` bit 27），物理 PPI 使能是 per-pCPU。原代码只在 guest 写
  `ISENABLER0` 时开物理 PPI，切 vCPU 时不同步，`ICENABLER0` 也不关。
- `vgic_sync_timer_ppi(v)` 在 load/resume 的 `vgic_restore` 后按当前 vCPU 同步；
  `ICENABLER0` 清 bit 27 时关物理 PPI。

## 结果

10 次 Linux gate **4/10**（基线 5/10）。失败形态不变：HSM 块全过，之后 VM1
CPU1 RCU stall / vtimer 不触发。

## 为什么保留提交但不合入

同步本身是正确性改进（共享 pCPU 的 PPI 状态应与当前 vCPU 一致），但不足以修复
flake；作为诊断基线保留在 HSM-007a 分支，待 EL2 侧取证后一起评估。

## 下一步

见报告：`timer_ppi_active`、LR0/EOI、CNTV 影子、`VCPU_BLOCKED_IO` 的 bg timer
覆盖；加临时 EL2 转储复现再定位。


## 尝试 2（SGI 优先级）

- 追踪结论：失败轮卡在 guest SMP stop；stop SGI（LR2, intid 1）pending，vtimer
  LR0 同为 0xA0 且 250 Hz，guest CPU1 一直取 timer。
- 修复：SGI LR 优先级 0x80；10 次 gate 7/10。
- 2-strike 停止；分支保留，未合入。


## 回退

两个修复都被 SVM 回归否决，回退 `ddbad1a`；只保留 ICENABLER 物理关闭。正确方向
是取自 guest GICR 的 LR 优先级与 QEMU vGIC 的等优先级选择（LR 顺序），不再硬编码。


## 尝试 3（LR 顺序）与撤回

- 按 spec 把 LR 重排为 LR0/1=SGI、LR2=timer、LR3=SPI，全部索引/注释/ADR 同步，
  host-test 与 `make test` 27 组通过。
- 10 次 Linux gate **5/10**（基线 5/10）；失败全是 `poweroff -f` 后 30 s 内无
  SYSTEM_OFF。LR 顺序假说证伪。
- 代码回退到 stash（`hv179 attempt3 lr reorder`）；spec 状态改为「已否决」并记录
  后续取证方向。HSM-007a 仍不合入。

## 尝试 4：根因与修复

- 挂起现场：idle 的 vCPU WFX/IRQH 冻结；`tdbg` 显示其 `cntv_ctl=0x7`
  （EL2 写的 IMASK + ISTATUS）、deadline 已过期、CNTHP 未武装。
- 根因：`mmio_forward` 阻塞点的 `vcpu_arch_put` 屏蔽了 CNTV，但调度器的自重选
  分支（同 vCPU 重新进入）跳过 resume，guest 便带着屏蔽的定时器运行；下一次
  put 把 `0x7` 写进影子后永久失效，WFI 再无唤醒源。
- 修复：阻塞点不再 put；`BLOCKED_IO` 交由调度器在真正切走时保存
  （`RUNNABLE || BLOCKED_IO`）。
- 验证：host-test 全绿；`make test` 27 组（26+1 VSPI）ALL PASS；Linux gate
  10/10（基线 5/10）。
