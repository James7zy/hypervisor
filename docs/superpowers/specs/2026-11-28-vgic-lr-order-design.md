# H-179：vGIC LR 顺序重排（SGI 先于 vtimer）

> **Status:** 已否决（2026-11-28）。按本设计完整实现并进入 gate 二进制后，
> 10 次 Linux gate 仍为 **5/10**（与基线相同），LR 顺序假说被证伪；代码已回退
> （stash 保留），本文件作为证据记录。归属
> [H-179](https://linear.app/jamestam/issue/H-179/quality-forwarded-mmio-blockwake-loses-vm1-cpu1-vtimer-rcu-stall)。
> 前两次尝试（PPI 同步、SGI 优先级 0x80）已被 SVM 回归否决并回退。
> 真实根因（2026-11-28，尝试 4）是 io_req 阻塞点的 put 与调度器自重选不对称，
> 与 LR 顺序无关，见[报告](../../reports/2026-11-28-hv179-vtimer-ppi-sync.md)。
>
> 2026-12-26 补：这里的 LR 表是被否决的方案。现在 LR0 只放 vtimer，LR1..LR3 每次 flush 按优先级重建；一个槽的状态、CPU_OFF 与远程清除的行为见 [vGIC 随机测试](2026-12-26-vgic-fuzz.md)。

## 结果（2026-11-28）

- 实现：LR0/LR1=SGI、LR2=vtimer、LR3=SPI 全部落地，`make host-test` 与
  `make test`（27 组）通过；objdump 确认 gate 链接的 `vgic.o` 使用新映射。
- 验证：HSM-007a 的 Linux gate 连续 10 次 = **5/10**（基线 5/10）。5 次失败
  形态完全相同：`poweroff -f` 后 30 s 内没有 `PSCI: VM1 SYSTEM_OFF`，输出停在
  `poweroff -f`。
- 结论：失败不是「等优先级下 vtimer 饿死 stop SGI」的选择顺序问题——把 SGI
  放到 LR0/LR1、timer 放到 LR2 后仍同样失败。后续取证应直接观察挂起时 VM1 的
  guest 状态（是否 RCU stall）与 EL2 侧 LR/CNTV/PPI 现场，而不是继续改 LR 顺序。

## 证据

- 追踪失败轮：`poweroff -f` 后 guest SMP stop 卡住；stop 的 SGI（intid 1）在 LR2
  pending、优先级 0xA0；vtimer LR0 也是 0xA0 且 250 Hz 持续；guest CPU1 一直取
  timer、不取 SGI。
- `qemu-9.2.4/hw/intc/arm_gicv3_cpuif.c` 的虚拟 LR 选择（`hppi` 计算）：
  `if ((thisprio < prio) || ((thisprio == prio) && (thisnmi & !nmi)))`——**等优先级
  时不替换**，即先扫描到的 LR 获胜（NMI 例外）。当前 LR0 = vtimer、LR1 = SPI、
  LR2/3 = SGI，因此等优先级下 timer 永远压过 SGI。
- ARM 规范的等优先级 tie-break 是 INTID 最小者；QEMU 用 LR 顺序近似。把 LR 按
  guest INTID 升序排列（SGI 0–15 → vtimer 27 → SPI 33）即可让两者一致。

## 目标

把 vGIC 的 4 个 LR 重新分配（角色不变，只换索引）：

| LR | 新用途 | guest INTID |
|---|---|---|
| LR0 | SGI slot 0 | 0–15 |
| LR1 | SGI slot 1 | 0–15 |
| LR2 | vtimer HW/SW 注入 | 27 |
| LR3 | 控制台 SPI 影子 | 33 |

- SGI 的 `vgic_sgi_place_lrs`/`vgic_place_sgis` 写 LR0/1；
- `vgic_inject_sw/hw` 写 LR2（`ICH_LR2_EL2`）；
- `vgic_inject_spi`/`vgic_reload_spi_lr`/`spi_shadow_pending` 的锁与影子换到 LR3；
- `vgic_save/restore` 的 LR0..3 读写随索引调整；SPI 的 publisher-wins 逻辑仍在
  对应的 LR3 上。
- 保持 guest 可见的优先级（0xA0）不变：本片只改 LR 顺序，不改优先级语义
  （ctxsw 的 active-priority 检查保持通过）。

## 非目标

- 不从 guest GICR IPRIORITYR 动态取 LR 优先级（后续可选改进；当前所有来源
  0xA0，顺序已能复现规范的 INTID tie-break）。
- 不改 vGIC 的 LR 数量（4）、不为 LPI/ITS 扩展。
- 不改 guest 的 GICR 布局/MMIO 模型。

## 影响面（必须同步）

- `hypervisor/arch/arm64/vgic/vgic.c`：`vgic_inject_sw/hw`（→LR2）、
  `vgic_inject_spi`、`vgic_reload_spi_lr`、`vgic_save/restore`（SPI 在 LR3）、
  `vgic_place_sgis`（LR0/1）、注释与 `ICH_LR*` 索引。
- `hypervisor/arch/arm64/vgic/vgic.h`、`vgic_lr.h`、`vgic_sgi_place.c`：注释。
- `hypervisor/arch/arm64/include/arch/vm.h`：`spi_shadow_pending`/`spi_lock`/
  `sgi_pending`/`timer_ppi_active` 的索引注释（不改布局）。
- `hypervisor/arch/arm64/irq/irq_handler.c`：LR1→LR3、LR0→LR2 的注释与
  `vgic_dbg` 文本。
- ADR-0010 新增 2026-11-28 修订段（新的 LR 表 + QEMU 依据）；ADR-0001 的
  `ICH_LR0` 与 ADR-0019 的 LR 索引引用同步。
- host `tests/host/vgic_sgi_place_test.c`：纯数组逻辑，不涉及寄存器索引，不改。
- SVM ctxsw/vtimer、Linux gate（HSM-007a）、host-test 全部回归。

## 边界条件与已知限制

- **SGI 槽内顺序不变**：`vgic_sgi_place_lrs` 仍按 `sgi_pending` 位序填槽，
  不按 INTID 排序；两个 SGI 同优先级时，先扫到的槽（LR0）获胜。SGI 内
  RESCHEDULE(1) 先于 CALL_FUNC(3) 是常见形态，与 INTID 升序大多一致；
  不为此重写槽分配。
- **active+pending 的 LR 不做搬运**：若 vtimer LR 同时 active+pending 且占用
  目标槽，SGI 放置照旧让位（返回剩余位），由 EOI 维护路径补槽；本片不新增
  移动/合并逻辑。
- **save/restore 对称性**：`vgic_save` 读 LR0/1（SGI）、LR2（vtimer）+
  `timer_ppi_active`、LR3（SPI，publisher-wins）；`vgic_restore` 按同映射写回，
  `gic_ppi_set_active` 紧邻 LR2 写入。
- **guest 优先级仍不读取**：LR 优先级维持 0xA0；guest 改写 GICR IPRIORITYR
  不会改变 LR 优先级。触发升级：出现依赖 guest 优先级的场景（如 guest 调低
  SGI 优先级后仍被 timer 压住），届时从 `g_vgicr[..].ipriorityr` 取编码值。

## 验证

- `make host-test`、`make test`（27 组；ctxsw、vtimer 必须保持）。
- HSM-007a 的 Linux gate（含 probe）连续 10 次：目标 10/10（基线 5/10）。
- 失败轮若仍出现，记录 LR/优先级现场，不盲改 guest 优先级。
- 独立测试专家复核；2-strike 不再叠加（这是按证据的第三次修复）。

## 风险

- HW 注入的 LR 从 0 换到 2：硬件转发（`ICH_LR2_EL2`）无架构限制，但需确认
  EOI/active 语义与 maintenance 不变。
- SPI 的 publisher-wins 锁改到 LR3；远程 publisher（console RX）与 restore 的
  顺序必须保持。
- 等优先级下 SGI/SPI 与 timer 的相对顺序按 LR 索引；高于 timer 优先级的其他
  来源不受影响。
- 真机（RK3588 的硬件 vGIC）遵循规范的 INTID tie-break，与新的 LR 顺序一致；
  仍需真机复验。
