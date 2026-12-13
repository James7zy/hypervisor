# ARM vGIC：用例覆盖 DIR 去激活由 ISACTIVER 置为 Active 的槽

日期：2026-12-13 · 架构：ARM64 · 范围：`tests/svm/cases/vtimer.c`、`tests/svm/expect/vtimer.txt`（只改用例）

- 来源：[置位写一片](2026-12-11-arm-vgic-set-writes.md)「不做」：用例没有覆盖 ISACTIVER 之后 guest 用 EOIR/DIR 去激活那个 Active-only 槽
- 风险：R2（验证 vGIC 的行为；只加用例，不改 hypervisor）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

`GICD_ISACTIVER`/`GICR_ISACTIVER0` 把中断放进 LR，状态为 Active-only，guest 并没有 ack 它。已有用例只用 `ICACTIVER` 释放这种槽；guest 自己用 `ICC_DIR_EL1`（EOImode=1，被 TC 陷入，由 `vgic_deactivate` 模拟）去激活它，没有用例覆盖。

决定（2026-12-13）：补一步用例。原计划顺带覆盖 [DIR 一片](2026-12-11-arm-vgic-dir.md)「不做」里的 `vgic_deactivate` 末尾的 `vgic_flush`，但实测表明软件中断的用例测不到它（见「验证」），那一条仍然留着。

## 设计

用例最后加一步：

1. SPI 40 用 `GICD_ISACTIVER1`、SGI 4 和 5 用 `GICR_ISACTIVER0` 置为 Active，三个 LR 全被 Active-only 槽占满；
2. 发 SGI 6，优先级 0x80。Active 的槽不会被挤出，所以它只能排队，等 2M 次循环仍未送达；
3. guest 对 SPI 40 执行 DIR，SGI 6 必须在 1000 次循环内送达（远小于 10 ms 的调度 tick，不会靠别的退出补上）；
4. 再 DIR SGI 4 和 5。最后检查 SGI 6 只到一次，SPI 40、SGI 4、SGI 5 都不再 Active。

放在用例最后，因为前面「SGI 7 挤出」等几步按绝对次数检查 SGI 4–6。

设计模式：沿用 vtimer 用例里「设状态、等、检查、打印一行」的做法。

## 验证

- QEMU `test-qemu-vtimer` 通过。
- 变异 (a)：去掉 `vgic_deactivate` 末尾的 `vgic_flush`，整个用例仍然 PASS。原因是 SGI 6 排队时，`vgic_lr_place` 给所有被占的软件槽都置了 EOI 位；DIR 把 SPI 40 的槽变成 Invalid 后，EOI 位立即触发 maintenance 中断，它的 flush 把 SGI 6 放了进去。所以对软件槽，末尾的 flush 和 EOI maintenance 互为备份。HW 槽（直通 SPI）不带 EOI 位：有中断排队时 `vgic_flush` 会置 UIE，但 underflow maintenance 要等有效的 LR 不超过 1 个才触发；所以只有被去激活的是 HW 槽、且还剩至少两个有效 LR 时，才只靠末尾的 flush。
- 变异 (b)：去掉末尾的 flush，同时让 `vgic_lr_place` 不置 EOI，新增这一行 FAIL；原有的「SGI 7 挤出」「SPI 40 越过八个排队的 SGI」两行也 FAIL。

## 不做

- `vgic_deactivate` 末尾的 flush 单独没有用例：要让一个直通 SPI 占着 HW 槽、被 guest 去激活，同时另外两个 LR 仍有效、还有中断在排队。SVM 用例里没有这样的设备。HW 槽的情况已由 [DIR HW 槽补位用例一片](2026-12-13-arm-vgic-dir-hw-refill-test.md) 补上（`irqinj` 里的直通 SPI）。
- 用 EOIR 去激活（EOImode=0）Active-only 槽：EOIR 不陷入，由硬件处理，与 hypervisor 的代码无关。
