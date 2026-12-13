# ARM：vtimer PPI 27 的物理屏蔽按 vCPU 记

日期：2026-12-13 · 架构：ARM64 · 范围：`vgic.c`、`vgic_v3_mmio.c`、`irq_handler.c`、`arch/vm.h`

- 来源：[ADR-0019](../../adr/0019-two-layer-state-division.md) 已知缺口「PPI 27 物理屏蔽」
- 风险：R3（中断注入、跨 VM 隔离）
- 时间盒：1 天
- 状态：已完成

## 背景与决定

vtimer 的 PPI 27 到达时，如果当前 vCPU 的 vGIC 接口还没打开（`ICH_VMCR_EL2.VENG1` = 0，Linux secondary 启动早期就是这样），EL2 不能按 HW=1 转发（guest 没法 deactivate，物理线会永远卡在 Active），于是改成软件 pending，并在这个 pCPU 的 redistributor 上屏蔽物理 PPI 27，等 guest 写虚拟 PPI 27 的 enable 时再打开。

屏蔽是 per-pCPU 的：同一个 pCPU 上的其它 vCPU（同 VM 或别的 VM）从此都收不到 timer 中断，直到屏蔽它的那个 guest 自己打开。Linux 下这个窗口很短；但一个 guest 只要把 `ICC_IGRPEN1_EL1` 写 0、装定 timer、再也不写 enable，就能让共享 pCPU 的另一个 VM 永久失去 timer 中断。这是跨 VM 的隔离问题。

决定（2026-12-13）：屏蔽状态按 vCPU 记，切换时按切入 vCPU 的状态写物理 enable。与 `timer_ppi_active`/`timer_ppi_pend` 的做法一致（它们也曾是 per-pCPU 的泄漏，ADR-0019 片 C）。

不照 KVM 改成「保持物理 Active 不屏蔽」：那样要在 guest 打开接口时补 deactivate，并处理软件 pending 与随后 HW 注入撞在 LR0 上的情形，改动面更大；按 vCPU 记屏蔽只动现有屏蔽点。

## 设计

- `vcpu_arch` 新增 `bool timer_ppi_masked`，放在 `timer_ppi_pend` 之后，落在已有填充里，偏移不变；
- `vgic_vtimer_mask(v, pcpu, mask)`：记到 vCPU，写物理 enable；只有 `pcpu` 是当前 pCPU 时才更新 per-pCPU 缓存 `vtimer_masked[]`。缓存只由所属 pCPU 在 EL2 IRQ 屏蔽下写，别的 pCPU 只会打开物理 PPI，所以「缓存为 false ⇒ 物理已打开」始终成立；反方向（缓存为 true、物理已打开）最多多来一次 PPI 27，由 handler 重新屏蔽；
- `irq_handler.c` 的 VENG1=0 分支、`vgicr_write_sgi` 的 ISENABLER0 PPI 27 都改调它（分别置位、清除）；
- `vgic_restore` 比较切入 vCPU 的屏蔽与 pCPU 缓存，不同才写缓存和 redistributor（多数切换不多一次 MMIO），不回写 vCPU 的标志，免得撤销别的 pCPU 刚做的清除；
- `vgic_init`（fresh load）清掉屏蔽，CPU_OFF 后 re-ON 的 vCPU 不继承旧屏蔽。这也闭合了 [CPU_OFF 时 vtimer 仍在计时](2026-12-13-arm-off-armed-vtimer-test.md) 里留下的 VENG1=0 变体。

设计模式：沿用 `timer_ppi_active`/`timer_ppi_pend`「per-vCPU 影子 + restore 写回」的现有写法，不新增结构。

`shortcut:` 另一 pCPU 上的 vCPU 写目标 vCPU 的 ISENABLER0，恰逢目标 vCPU 在它的 pCPU 上切入：切入读到旧的屏蔽值、在远端打开之后又关掉物理 PPI，屏蔽保留到目标下次切入（阻塞后的重新选中不算切入）。只有同一 VM 的 vCPU 能写目标的 frame，所以这是 guest 对自己的影响，不跨 VM；Linux 只在自己的 frame 上打开 PPI 27。

第一版缓存由远端写入，gate-② 审查指出：本地屏蔽与远端打开交错时，缓存会停在「打开」而物理已关，之后切入的未屏蔽 vCPU（可能属于别的 VM）比较相等、不写 redistributor，timer 就死了；攻击 VM 可以反复触发这个窗口。改成只由所属 pCPU 写缓存后，这一跨 VM 竞态消失。

## 验证

- `preempt` 用例（两个 vCPU 共享 pCPU0，有 tick）新增：vCPU1 写 `ICC_IGRPEN1_EL1`=0，装 1 ms timer 并让它到期（EL2 屏蔽 PPI 27），之后关 timer、不再打开；vCPU0 的 PPI 27 早已打开，再装 1 ms timer，200 ms 内必须收到一次。
- vCPU1 关 timer 后读自己的 `GICR_ISPENDR0` bit 27（LR0 里的软件 pending），确认 EL2 走的是接口关闭的分支。
- develop 上这一行 FAIL（TDD 的红）。
- 变异：restore 不应用屏蔽，同一行 FAIL。
- host：`vgic_mmio_test` 的桩检查 MMIO 路径只会清除屏蔽；`check-offsets-target` 不变通过。
- `test-qemu-vtimer`、`test-qemu-ctxsw` 照常通过。
- 六项门禁在 6241ac5f（第一版）全部 rc=0；按审查修改缓存写入规则后重跑：`make test` rc=0（pause_confirm 故障注入轮按设计报 FAIL）、`make test-linux` rc=0、`test-qemu-preempt` 通过，变异「restore 不写物理 enable」FAIL。复审 PASS。
- gate-② 审查第一轮 CHANGES REQUIRED（1 major：远端写缓存的跨 VM 竞态；1 minor：用例要证明走了 VENG1=0 分支），均已修。

## 不做

- 改成 KVM 式「保持物理 Active」的方案（见上）。
- RK3588 未跑。
