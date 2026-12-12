# ARM vGIC：优先级刷新补两个 QEMU 用例（SPI 调高、SGI 调低）

日期：2026-12-12 · 架构：ARM64 · 范围：`tests/svm/cases/vtimer.c`

## 背景与决定

[优先级刷新一片](2026-12-12-arm-vgic-reprio.md) 只用 GICR 的 SGI 调高验证。它的「不做」记了两条：GICD（SPI）这条路径没有单独的 QEMU 用例；
降低优先级没有单独测。两条都只缺测试，不改 hypervisor。

决定（2026-12-12）：作为一片只加测试的切片补上，时间盒 0.5 天。

## 设计

在 vtimer 用例最后加两步：

- SPI 40 以 0xA0 经 `GICD_ISPENDR1` 列入，PMR 0x90 屏蔽住；GICD 字节写把它调到 0x80，它必须在屏蔽打开前到达，且只到一次。
- PSTATE.I 置位时发 SGI 10（0x80），它列入但不被取走；把它调到 0xA0、PMR 设 0x90 后清 PSTATE.I，它必须不进来；屏蔽打开后到一次。
  用 PSTATE.I 而不是 PMR 挡住它，是因为 0x80 高于 PMR 0x90，否则一发就被取走，来不及调低。

设计模式：沿用 vtimer 用例里 SGI 9 一步的写法，不新增结构。

## 验证

- `make test-qemu-vtimer` 两行新输出都 PASS。
- 变异 A：只去掉 GICD `IPRIORITYR` 写设置的 `reprio` 掩码，SPI 那一行 FAIL，SGI 10 那一行仍 PASS（GICR 的路径不受影响）。它能失败，是因为忙等期间没有别的 flush：时间片到期时自我重选不走 `vgic_flush`。将来若每次进入 guest 都 flush，这个变异就不再失败，要换别的手段观察。
- 变异 B：只去掉 `vgic_flush` 里对只 pending 槽的优先级刷新，SGI 9、SPI 40、SGI 10 三行都 FAIL。

## 不做

- LPI 的优先级刷新仍没有 QEMU 用例（见 [INV 刷新一片](2026-12-12-arm-vits-inv-reprio.md) 的「不做」）。已由 [vITS 端到端用例](2026-12-12-arm-vits-lpi-e2e.md) 补上。
- vtimer 所在的 LR0 不刷新，原有 `shortcut:` 不变。
