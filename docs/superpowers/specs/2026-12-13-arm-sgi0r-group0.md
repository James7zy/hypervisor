# ARM：ICC_SGI0R_EL1 与 ICC_ASGI1R_EL1 只发 Group 0 的 SGI

日期：2026-12-13 · 架构：ARM64 · 范围：`vgic_sgi.c`、`vmexit.c`

- 来源：自查 `ICC_*` 陷入分支（对照 KVM `access_gic_sgi`）
- 风险：R2（vGIC 中断注入语义）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

`ICH_HCR_EL2.TC` 让 guest 写 `ICC_SGI1R_EL1`、`ICC_ASGI1R_EL1`、`ICC_SGI0R_EL1` 都陷入 EL2，三者原来一律交给 `vgic_sgi_trap`，当作 Group 1 的 SGI 发出。vGIC 报告 `GICD_CTLR.DS`=1（只有一个安全状态），照 KVM（`sys_regs.c` 的 `access_gic_sgi` 与 `vgic_v3_queue_sgi`）的读法：`ICC_SGI0R_EL1` 只产生 Group 0 的 SGI；`ICC_ASGI1R_EL1` 在 DS=1 时没有「另一安全状态」的 Group 1 可发，等同于 `ICC_SGI0R_EL1`；`ICC_SGI1R_EL1` 按目标的分组产生任一组。QEMU 9.2.4 的 GIC 模型对前两者一致，对 `SGI1R` 不同：目标配成 Group 0 时丢弃。本 vGIC 不投递 Group 0，这一差别只体现在 `GICR_ISPENDR0` 的读回上，本片沿用 KVM。

原来的做法让 guest 用 `ICC_SGI0R_EL1` 也能发出 Group 1 的 SGI，与硬件不一致。

决定（2026-12-13）：照 KVM：`SGI0R`/`ASGI1R` 只给目标 `IGROUPR0` 对应位为 0（Group 0）的 SGI 置 pending。本 vGIC 不建模 Group 0（LR 都是 Group 1，`vgic_v3_mmio.c` 的 `shortcut:`；Group 0 的 SGI 不算 enabled），所以这样的 pending 不会投递；guest 把它改成 Group 1 之后，在目标的下一次 flush（kick、tick、resume 或 maintenance）时列入。

## 设计

- `vgic_sgi_trap(sgi1r, g1)` 多一个参数；`!g1` 时跳过 `IGROUPR0` 对应位为 1 的目标（不置 pending、不 kick、不唤醒）；
- `vmexit.c` 按 op2 传入：5（`SGI1R`）为 true，6（`ASGI1R`）、7（`SGI0R`）为 false。

设计模式：在现有的 SGI 分发函数里加一个过滤条件，不新增结构。

## 验证

- `vtimer` 用例末尾：SGI 10 是 Group 1，先写 `ICC_SGI0R_EL1`、`ICC_ASGI1R_EL1`，都不能收到；再写 `ICC_SGI1R_EL1`，收到一次。develop 上 FAIL（TDD 的红）。
- 变异：三种写法都当 Group 1（vmexit 传 true），该行 FAIL。
- host：`vgic_sgi_test` 新增定向用例（Group 1 的 SGI 不经 `SGI0R` 发出、Group 0 的会置 pending 并 kick、`SGI1R` 两组都发），fuzz 随机分组与随机 g1；去掉过滤后定向用例与 fuzz 都 FAIL。
- 六项门禁在 30aae908 全部 rc=0；之后只改了注释与文档，重新构建并跑 `test-qemu-vtimer`。
- gate-② 审查 PASS（R2），3 条 minor 已按上文处理。

## 不做

- 建模 Group 0（FIQ、`ICC_IAR0`、`ICC_IGRPEN0`）：没有 guest 用。
- 写 `GICR_IGROUPR0` 把挂起的 SGI 改成 Group 1 时不触发 drain（`ISENABLER0` 会）：静默的 guest 要等下一次 flush 才收到。原来经 `SGI1R`/`ISPENDR0` 就能走到这一缺口，本片多了一条路。需要时照 `ISENABLER0` 加 `post->drain`。
- WFI 阻塞前的复查（`vmexit.c`）看未过滤的 `sgi_pending`，一个不可投递的 Group 0 位会让阻塞立即醒来。这条路径现在走不到（只有队列非空时才置 TWI），未 enable 的 SGI 本来也是这样。
- AArch32 的 `ICC_SGI*R`：本项目不支持 AArch32 guest。
- RK3588 未跑。
