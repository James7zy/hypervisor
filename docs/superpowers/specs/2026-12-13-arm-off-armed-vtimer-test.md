# ARM：CPU_OFF 时 vtimer 仍在计时的回归测试

日期：2026-12-13 · 架构：ARM64 · 范围：`tests/svm/cases/psci.c`（只改测试与文档）

- 来源：[ADR-0019](../../adr/0019-two-layer-state-division.md) 已知缺口 N2「CPU_OFF 不存 vtimer/vGIC」
- 风险：R2（守 PSCI/vGIC 行为、关闭 ADR 已知缺口；只改测试）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

N2 记的是：guest 带着未屏蔽、已装定的 vtimer 做 CPU_OFF，期限在 vCPU 关着时到期。CPU_OFF 不做 put，`CNTV` 硬件仍是这个 vCPU 的，到期后 EL2 把 PPI 27 以 HW=1 注入它的 LR0，物理 PPI 留在 Active。re-ON 时如果 Active 没有清掉，这个 pCPU 的 vtimer PPI 就再也不来了。

复核（2026-12-13）：这条已经闭合，但没有测试。闭合它的是两处：fresh load 先把 `CNTV_CTL` 写成 IMASK（旧期限不再触发），vGIC restore 再按新 vCPU 的影子写回物理 PPI 27 的 pending/active（`gic_ppi_set_active`，清掉到期留下的 Active）。现有用例只测「手动 pend 后带着 Active 关机」，测之前先把 timer 关了，没有覆盖「带着装定的 timer 关机、关着时到期」。

决定：只加回归测试，把 N2 从 ADR-0019 划掉。顺便划掉 ADR-0019 里两条早已修好的旧缺口（`CNTP_*` 未保存、`ICC_RPR` 返回常量 0）。

## 设计

`psci` 用例在 vCPU1 第一次 re-ON 之后继续：

1. vCPU1 屏蔽 IRQ，`CNTV_TVAL` 装 5 ms、`CNTV_CTL`=1（使能、不屏蔽），立即 CPU_OFF；
2. vCPU0 轮询 `AFFINITY_INFO` 到 OFF，再按 `CNTVCT`（限 50 ms）轮询 vCPU1 的 `GICR_ISPENDR0` bit 27：到期后 EL2 把它以 HW=1 注入 OFF vCPU 的 LR0，读到 1 才证明期限确实在 OFF 期间到期（pCPU1 此时空闲），否则后面的 re-ON 什么也没测到；
3. vCPU0 再次 CPU_ON（`reon_round`=1，复用 `reon_entry`）；
4. vCPU1 开 GIC、使能 PPI 27、开 IRQ，等 2 ms：不能收到旧的 timer 中断；再装 1 ms 期限，必须收到一次（`CNTVCT` 限 50 ms）。

设计模式：沿用 `psci` 用例的标志位握手与 re-ON 入口，不新增结构。

## 验证

- develop 上新的四行都通过（缺口已闭合，这是回归测试，不是 TDD 的红）。
- 变异 (a)：restore 不写回物理 PPI 27 的 Active（删 `gic_ppi_set_active`）：「vtimer fires after a CPU_OFF that left it armed」FAIL；改为轮询后「expired while vCPU1 was OFF」也 FAIL（前面手动 pend 那一段已让物理 PPI 卡在 Active，OFF 期间根本到不了），此前的各行仍过。也就是说，这条路径之前没有任何测试守着。
- 变异 (b)：fresh load 不写 `CNTV_CVAL/CTL`：「not taken at the re-ON」与「fires after」两行 FAIL。
- `make test` 在 502ed540 上 rc=0（pause_confirm 故障注入轮按设计报 FAIL）；改为轮询 ISPENDR0 后 `test-qemu-psci` 重跑通过，变异 (a) 重跑仍被抓到。
- gate-② 审查 PASS（R2），4 条 minor 已修。

## 不做

- 期限在 vCPU **还在运行、IRQ 屏蔽**时到期、再 CPU_OFF 的形状：LR0 里留着 HW=1 的 Pending，由 `vgic_cpu_off` 只处理 LR1–3 的现状决定；fresh load 的 restore 同样清掉，这一片不单独测。
- RK3588 未跑。
