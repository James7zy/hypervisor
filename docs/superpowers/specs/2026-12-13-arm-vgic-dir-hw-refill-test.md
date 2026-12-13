# ARM vGIC：用例覆盖 DIR 去激活 HW 槽后的补位

日期：2026-12-13 · 架构：ARM64 · 范围：`tests/irqinj/irqinj_main.c`、`tests/run_irqinj_test.sh`（只改用例）

- 来源：[DIR 一片](2026-12-11-arm-vgic-dir.md) 与 [DIR 去激活用例一片](2026-12-13-arm-vgic-dir-active-test.md)「不做」里的「被去激活的是 HW 槽时，`vgic_deactivate` 末尾的 flush 是唯一的补位，没有用例」
- 风险：R2（vGIC 测试；产品代码不变）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

guest 在 EOImode=1 下对一个 HW 槽（直通 SPI）执行 DIR 时，`vgic_deactivate` 让这个槽变成 Invalid，经 `gic_deactivate` 去激活物理 SPI，然后在末尾 `vgic_flush`，把排队的中断放进空出来的槽。HW 槽不会被置 EOI 位，所以不会触发 EOI maintenance。本项目也不开 NPIE。另外两个槽仍有效时，也不会触发 underflow。这种情况下，排队的中断只能靠这次 flush 补上，否则要等下一次退出。SVM 用例里没有直通设备，`irqinj` 用例有：物理 SPI 100 直通给 VM1 的 45 号线。

决定（2026-12-13）：在 `irqinj` 里补一步，不改产品代码。

## 设计

VM1 收到第 6 次直通投递（重新绑定之后的那一次）时，在 handler 里执行 `pt_dir_refill`：

1. 用 `GICD_ISACTIVER1` 把 SPI 40、41 置为 Active。加上正在处理的 45（HW 槽），LR1..LR3 全是 Active 槽；
2. 给自己发 SGI 1。没有空槽，它只能排队。读 `ICC_HPPIR1_EL1` 应为 1023：HPPIR 只看 LR，所以这说明 SGI 1 不在 LR 里；
3. 置 EOImode=1，先 EOIR（只降优先级），再 DIR（陷入，进入 `vgic_deactivate`）；
4. 再读 `ICC_HPPIR1_EL1`，应为 1，即 SGI 1 已经在 LR 里；
5. 恢复 EOImode=0，用 `GICD_ICACTIVER1` 清掉 40、41，从 handler 返回后 SGI 1 照常送达；VM1 最后检查一共收到两次 SGI 1（开头一次，这里一次）。

VM0 原有的检查「45 号线的物理 SPI 不再 Active」现在验证的是 DIR 对物理 SPI 的去激活（`gic_deactivate`），不再是 EOI 经 HW 链接的去激活；后者仍由前五次投递（电平绑定）覆盖。脚本在 `n=6` 之后等新的一行。

设计模式：沿用 `irqinj` 里「handler 按投递次数做一步、打一行」的做法，不新增结构。

## 验证

- `test-qemu-irqinj` 在本片上通过（产品代码与 develop 相同）；`make test` rc=0（D 主机，a3e31a75，`pause_confirm` 故障注入轮按设计报 FAIL）；加上 SGI 计数检查后单独重跑 `test-qemu-irqinj` 通过。
- 变异 (a)：去掉 `vgic_deactivate` 末尾的 `vgic_flush`。新的一行 FAIL（HPPIR 前后都是 1023）。
- 变异 (b)：去掉 HW 槽的 `gic_deactivate`。VM0 的「pt edge still active」FAIL。
- 灵敏度：DIR 返回到第二次读 HPPIR 之间若恰好来了物理中断（kick 或时间片 tick），它的 flush 也会放进 SGI 1，变异 (a) 可能偶尔漏抓；窗口只有几条指令，不会误报。

## 不做

- HW 槽 DIR 之后只剩一个有效槽（会触发 underflow）的情况：那时 maintenance 也会补位，不是唯一路径。
- 电平线的 resample 槽在 DIR 之后的补位：走同一个 `vgic_flush`。
- RK3588 未跑（GIC-600 上的 `GICD_ICACTIVER` 去激活见 [ICPENDR 一片](2026-12-11-arm-vgic-icpendr.md)）。
