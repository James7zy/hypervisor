# H-179：共享 pCPU 上物理 vtimer PPI 的 vCPU 间同步

> **Status:** 修复（Quality Loop）。日期 2026-11-28。归属
> [H-179](https://linear.app/jamestam/issue/H-179/quality-forwarded-mmio-blockwake-loses-vm1-cpu1-vtimer-rcu-stall)。
> 触发：HSM-007a 的 Linux gate 10 次 5 次失败（VM1 CPU1 RCU stall）。

## 根因

- guest 的 vtimer PPI 27 使能状态是 **per-vCPU**：`g_vgicr[vm][vcpu].isenabler0`
  的 bit 27。
- 物理 PPI 27 的使能是 **per-pCPU**（GICR）；现有代码只在 guest 写
  `ISENABLER0` 时 `gic_ppi_set_enable(pcpu, 27, true)`；`ICENABLER0` 只清影子，
  不关物理；vCPU 换入（load/resume）时也不按新 vCPU 的 `isenabler0` 同步。
- 共享 pCPU 上（Linux gate 2x2-on-2）一次 block/wake 会强制换入另一个 vCPU；
  物理 PPI 27 可能仍带着前一个 vCPU 的 mask（或早期 SMP 的 mask），新 vCPU 的
  vtimer 中断永远不来 → guest CPU1 RCU stall，`poweroff` 挂住。
- HSM-007a 的 probe 是第一个让真实 Linux guest 高频走 block/wake 的路径。

## 修复

1. `vgic_sync_timer_ppi(struct vcpu *v)`：按 `v->owner->id`/`v->vcpu_idx` 读
   `g_vgicr` 的 bit 27，对 `BOARD_VTIMER_IRQ` 调
   `gic_ppi_set_enable(vcpu 的亲和 pCPU, 27, bit)`。
2. `vcpu_arch_load()` 与 `vcpu_arch_resume()` 在 `vgic_restore(v)` 之后调用它。
3. `VGICR_ICENABLER0` 写清除 bit 27 时同时关物理 PPI。

## 验证

- HSM-007a 的 Linux gate（含 probe）连续 10 次；基线 5/10 失败。
- `make test`（SVM/vGIC/vtimer 场景）与 `make test-linux` 回归。
- 不改变 fresh load 的 CNTV IMASK 语义；影子在 guest 重新编程前是旧值，
  同步只会提前使能一个 IMASK 的 timer，无害。

## 风险

- 物理 PPI 的使能目标是 vCPU 的静态亲和 pCPU；当前无迁移。
- 同一 pCPU 上两个 vCPU 的 enable 状态在切换瞬间以现场 vCPU 为准；
  另一个 vCPU 的 timer 在其下次换入时同步。
- 真机（RK3588）的 GICR/vtimer 行为仍需复验。
