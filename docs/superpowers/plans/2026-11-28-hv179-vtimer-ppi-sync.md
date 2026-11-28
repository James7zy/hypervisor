# H-179 修复计划：vtimer PPI 的 vCPU 间同步

> 设计见 [spec](2026-11-28-hv179-vtimer-ppi-sync-design.md)。在 HSM-007a 分支
> （`feature/hsm007-io-req`）上修复并验证，随后一起合入 `dev`。

## 任务 1：修复

- `hypervisor/arch/arm64/vgic/vgic_v3_mmio.h`：声明
  `void vgic_sync_timer_ppi(struct vcpu *v);`。
- `vgic_v3_mmio.c`：实现（读 `g_vgicr` 的 bit 27，`gic_ppi_set_enable`）；
  `VGICR_ICENABLER0` 清 bit 27 时关物理 PPI。
- `hypervisor/arch/arm64/guest/vm.c`：`vcpu_arch_load()`/`vcpu_arch_resume()`
  在 `vgic_restore()` 后调用。
- 提交：`[kernel][fix] vgic: sync the physical vtimer PPI on vCPU switch`。

## 任务 2：验证

- 单次 `make test-linux` 通过后，连续 10 次；记录 pass/fail（基线 5/10）。
- `make test`（SVM/vGIC/vtimer）回归；`make test-linux` 的 survivor 测试仍绿。
- 若 10 次仍有失败：记录第 2 次修复尝试或停止（2-strike），不改 HSM-007a 的
  test/feat。

## 任务 3：文档与合入

- 报告/devlog：`docs/reports|devlog/2026-11-28-hv179-vtimer-ppi-sync.md`；
  更新 HSM-007a 报告的关卡②（REJECT → 修复后稳定）。
- 合入：HSM-007a 分支的 test/feat/docs + 本修复；`git rebase dev` →
  `--ff-only` 到 `dev`。
- Linear：H-179 关闭（附 10 次证据）；H-148 保持 In Progress（DM/超时缺口）。

## 完成判据

- 10/10（或记录残余失败并停止）；
- `make test` / `make test-linux` 绿；
- 文档与 Linear 同步。
