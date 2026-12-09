# HV-042/ARM 第一片：SGI 与 SPI 共用 LR1–LR3 —— 切片报告

> 日期：2026-12-01。Linear [H-226](https://linear.app/jamestam/issue/H-226)（父票 HV-042 / H-203）。
> 设计见 [spec](../superpowers/specs/2026-12-01-hv042-arm-lr-alloc-design.md)，模型见
> [ADR-0033](../adr/0033-generic-virq-core.md)，原理见 [devlog](../devlog/2026-12-01-hv042-arm-lr-alloc.md)。

## 交付

| commit | 内容 |
|---|---|
| `754a47e` | irqinj：3 条 SPI + 1 个自发 SGI 同时 pending；`vgic_lr_place_test`；偏移 pin（`state` 0x50C、`launched` 0x510）；xvm 注释更新 |
| `a7c0c72` | `spi_pend` 位图取代 `spi_q`；`vgic_lr_place`（推广自 SGI 放置）；`vgic_flush` 取代四个入口；`spi_q` 与其边界豁免删除 |

## 验证

- RED（测试提交，旧实现）：`IRQINJ VM1 got=2 sgi=1 bad=0` → `FAIL no irq after enable`（第三条 SPI 被深度 2 队列丢弃）。
- GREEN（`a7c0c72`）：`make host-test` 全绿；`make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）；`make test-linux` 连跑 3 次均 `Linux XVM PASS`。

## 关卡② 评审

独立评审 **PASS**。已核对：被取走未放置的位都会放回、远端中途置位随后有 kick、非当前 vCPU 的
flush 由 resume/load 补上、空 LR 每次清零不会形成 EOI 风暴、所有 `vgic_flush` 调用方都不持
`spi_lock`/`sgi_lock`/`vgic_mmio_lock`、偏移只影响已 pin 的通用尾部；irqinj 能抓到坏的分配器
（重选同一 vCPU 不 flush，SGI 只能经维护中断补槽到达）。发现与处理：

1. `vgic_sgi_take` 连未使能的 SGI 一起取走，取走到放回之间跨核的使能写读到 0、可能漏一次 flush；
   `ICPENDR0` 清除可能被放回撤销。**已修**：只取“pending 且已使能”的位。
2. 文档与注释漂移（`vgic-injection.md`、`current-architecture.md`、xvm 注释称 SGI 7 经补槽到达）。**已更新**；
   顺带修正钩子契约表里上一片漏改的两行。
3. ADR-0033 决策 6 写的是 UIE 与优先级顺序，实现是 EOI 位与 INTID 顺序。**已在 ADR 加实现说明**。
4. 8 项上限路径无测试、若干既有缺口：写入 spec「不做」。

## 已知缺口

- vtimer 进分配器、按 IROUTER 路由、EOI 回调 `virq_eoi`、电平线去重：HV-042/ARM 第二片。
- 直通线（HW=1）不能用 EOI 位补槽，需 UIE：随 HV-019/ARM。
- spec「不做」列出的既有缺口。

## 度量

派发 subagent 1 次（关卡② 评审）；评审打回 0 次（PASS 附 1 条当场修复）；Linux gate 3/3。
