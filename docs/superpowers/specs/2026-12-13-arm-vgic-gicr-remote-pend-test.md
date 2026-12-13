# ARM vGIC：用例覆盖写别的 vCPU 的 GICR_ISPENDR0

日期：2026-12-13 · 架构：ARM64 · 范围：`tests/svm/cases/psci.c`（只改用例）

- 来源：[live PPI 一片](2026-12-11-arm-vgic-live-ppi.md)「不做」里的「写别的 vCPU 的帧（跨 vCPU 的 `drain` 和 `sched_wake`）没有单独的用例」
- 风险：R2（vGIC 测试；产品代码不变）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

guest 写别的 vCPU 的 `GICR_ISPENDR0` 时，SGI 进目标 vCPU 的 `sgi_pending`；MMIO 返回后的 post 阶段（`drain`）kick 目标 pCPU 并 `sched_wake` 阻塞中的目标，目标 resume 时 `vgic_restore` 把它放进 LR。原有用例只写自己的帧，这条跨 vCPU 路径没有覆盖。`psci` 用例里 vCPU1 本来就在 pCPU1 上用 CPU_SUSPEND 阻塞、再由 SGI 5（`ICC_SGI1R`）唤醒，在它后面再加一轮即可。

决定（2026-12-13）：补用例，不改产品代码。

## 设计

在 SGI 5 唤醒之后加一轮握手（标志 10、11、12）：

1. vCPU1 再次 CPU_SUSPEND 阻塞（标志 11）；
2. vCPU0 等一会儿，让 pCPU1 真正进入阻塞后的空闲，然后写 vCPU1 帧的 `GICR_ISPENDR0` 第 7 位；
3. vCPU1 被唤醒，handler 收到 SGI 7 后置标志 12。

设计模式：沿用 `psci` 现有的 `sec_flag` 握手，不新增结构。

## 验证

- `test-qemu-psci` 在 develop 上通过；`make test` rc=0（D 主机，cdd7011d，`pause_confirm` 故障注入轮按设计报 FAIL）。
- 变异：`VGICR_ISPENDR0` 写不发 `post->drain`：vCPU1 一直阻塞，新行和其后依赖 vCPU1 的各行都 FAIL。
- 变异能被抓到的前提是写入发生在 vCPU1 阻塞之后：若写入早于 `vcpu_arch_block`，阻塞前的 `vgic_flush` 会自己放进 SGI 7 并唤醒，变异也能通过。用例靠写入前的 50M 次空转保证顺序，和 SGI 5 那一步的假设相同；真实代码两种顺序都通过，不会误报。

## 不做

- 写一个正在别的 pCPU 上运行（没有阻塞）的 vCPU 的帧：走同一个 `drain`，只是没有唤醒这一步，没有单独的用例。
- 写 OFF vCPU 的帧：SGI 照旧在 CPU_ON 时丢弃（[OFF pending 一片](2026-12-11-arm-vgic-off-pending.md)）。
