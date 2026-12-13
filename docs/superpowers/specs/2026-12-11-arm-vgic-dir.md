# ARM vGIC：模拟 guest 的 ICC_DIR_EL1（EOImode=1）

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`vmexit/vmexit.c`

## 背景与决定

`ICH_HCR_EL2.TC=1` 是为了拦截 guest 的 SGI 写，但它同时会 trap `ICC_DIR_EL1`。原来的 sysreg trap 把 DIR 当未知寄存器处理：打印一行日志，写入丢弃。代码里有一条 `ponytail:` 注释承认这一点，并写明了触发条件：出现用 EOImode=1 的 guest 之前，要先实现 DIR。

- 现状：Linux 在 EL1 用 EOImode=0，所有 SVM 用例也是（vtimer 用例在 EOImode=0 下写 DIR，被丢弃，没有影响）。所以触发条件还没满足。
- 决定（2026-12-11）：QEMU 上能验证的 ARM 工作已经做完（OP-TEE 客户端三片），剩下的都要等板子或未满足的触发条件。在剩余的 ARM shortcut 中挑这一条提前做，理由有三：
  - 它是唯一一条按架构算错误的：一次架构定义的寄存器写被静默丢掉；
  - 改动小；
  - QEMU 上能做出直接的正反例。
  这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

- `vmexit.c` 的 GIC sysreg trap 增加 `ICC_DIR_EL1`（op0=3 op1=0 CRn=12 CRm=11 op2=1）写，交给 `vgic_deactivate(vINTID)`。
- `vgic_deactivate`（`vgic.c`）在 trap 发生的 pCPU 上直接操作 live LR，做虚拟 CPU 接口本该做的事：
  1. `ICH_VMCR_EL2.VEOIM == 0`：直接返回。EOIR 已经 deactivate，架构上此时写 DIR 是 UNPREDICTABLE。
  2. 读 LR0..LR3，由纯函数 `vgic_lr_deactivate`（放在 `vgic_lr_place.c`，host 可测）找到保存该 vINTID 且带 Active 的槽，清 Active（Active→Invalid，Active+Pending→Pending）。找不到就什么都不做：deactivate 一个不在 active 状态的中断没有效果。
  3. 写回该 LR。若 `LR.HW=1`，再用 `gic_deactivate(pINTID)` 释放物理中断，例如 vtimer 的 PPI 27、直通 SPI。这一步就是硬件在 EOImode=0 下经 LR 链接自动做的事。
  4. 调 `vgic_flush`：槽上若带 EOI，硬件本来会发 EOI maintenance，现在这个事件被 trap 吃掉了，所以由这里完成补位和电平重采样。（更正：第 3 步写回的 LR 是 Invalid 且带 EOI，这本身就让 `ICH_EISR_EL2` 置位、发出 EOI maintenance，事件并没有被吃掉；对软件槽，这里的 flush 与 maintenance 互为备份，见 [DIR 去激活用例一片](2026-12-13-arm-vgic-dir-active-test.md)。）
- 设计模式：不引入新结构。trap 分发沿用现有的 sysreg switch；补位复用 maintenance 路径的 `vgic_flush`；LR 位运算放在已有的纯函数模块里，和 `vgic_lr_place` / `vgic_lr_completed` 一起。考虑过把 TC 关掉，让硬件直接处理 DIR，但 SGI 路由依赖 TC，所以放弃。

## 验证

- host：`vgic_lr_place_test` 增加 DIR 用例：
  - HW 槽、Active+Pending 槽各 deactivate 一次；
  - 只有 Pending、已经 deactivate 过、不存在这三种情况都是空操作。
- QEMU：`vtimer` 用例增加第二阶段：guest 设 `ICC_CTLR_EL1.EOImode=1` 并读回确认，然后连续收 3 次 vtimer 中断和 3 次给自己的 SGI，每次都是 EOIR 加 DIR。上一次没有 deactivate，下一次就收不到：LR 停在 Active，或物理 PPI 停在 Active。另设 forbid 文件，要求日志里不出现 `unhandled sysreg`。
- 变异：
  - 去掉整个 DIR 模拟：用例在第二阶段卡住，判 FAIL；
  - 只去掉物理 deactivate：同样 FAIL，因为 timer 第二次不再触发。

## 不做

- 对不在 LR 里的 INTID 写 DIR：硬件会增加 EOIcount，并在 LRENP 时发 maintenance。这里不模拟，因为本项目从不置 `ICH_HCR_EL2.LRENPIE`，EOIcount 没有可见作用。这种情况确实会发生：`vgic_inject_sw/hw` 会无条件改写 LR0，VENG1 从关到开时可能覆盖一个 Active 的条目。这是本片之前就有的行为。
- LPI（vINTID ≥ 8192）的 DIR 忽略：架构上 LPI 在 EOImode=1 下由 EOIR 直接 deactivate，DIR 对它没有作用，KVM 也是这样处理的。
- 没有测试覆盖 `vgic_deactivate` 末尾的 `vgic_flush`（vtimer 用例里没有排队的中断，也没有电平重采样的槽）。它和 maintenance 路径共用同一个函数，由现有的 SPI 和电平线用例覆盖。[DIR 去激活用例一片](2026-12-13-arm-vgic-dir-active-test.md) 实测：对软件槽去掉它不影响任何用例；只有被去激活的是 HW 槽时它才是唯一的补位，那种情况仍然没有用例。HW 槽的情况已由 [DIR HW 槽补位用例一片](2026-12-13-arm-vgic-dir-hw-refill-test.md) 补上（`irqinj` 里的直通 SPI）。
- `ICC_RPR_EL1` 仍然读回 0。已由 [RPR/CTLR 一片](2026-12-11-arm-vgic-rpr-ctlr.md) 补上。
- 超过 4 个 LR 的实现仍然只用前 4 个。
