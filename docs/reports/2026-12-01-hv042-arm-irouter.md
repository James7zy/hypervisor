# HV-042/ARM 第二片：SPI 按 GICD_IROUTER 路由 —— 切片报告

> 日期：2026-12-01。Linear [H-226](https://linear.app/jamestam/issue/H-226)（父票 HV-042 / H-203）。
> 设计见 [spec](../superpowers/specs/2026-12-01-hv042-arm-irouter-design.md)，模型见
> [ADR-0033](../adr/0033-generic-virq-core.md)，原理见 [devlog](../devlog/2026-12-01-hv042-arm-irouter.md)。

## 交付

| commit | 内容 |
|---|---|
| `ccd448b` | irqinj：VM1 用 PSCI CPU_ON 拉起 vCPU1，43 先路由到 vCPU1 再注入，44 pending 时改路由；vCPU1 必须收到两者（位掩码 = 3），vCPU0 一条都不能收到 |
| `2f91523` | `vgicd_spi_target` 解 IROUTER；`vm_arch_virq_route` 调它；IROUTER 写搬移 pending；`ISENABLER`/`ICPENDR` 覆盖所有 vCPU；`stats.line` 移到 raise 钩子；vuart 与 vGIC 文件头注释更新 |

## 验证

- RED（测试提交，旧实现）：`IRQINJ VM1 FAIL unexpected intid`（43 打到了 vCPU0）。
- GREEN（`2f91523`）：`make host-test` 全绿；`make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）；`make test-linux` 连跑 3 次均 `Linux XVM PASS`。

## 关卡② 评审

独立评审 **PASS**，无 Critical。已核对：IROUTER 解码（IRM、Aff0–Aff3 掩码）与 `VMPIDR_EL2 = vcpu_idx`
一致；搬移在 `vgic_mmio_lock` 外执行，`vgic_spi_clear` 在 `spi_lock` 下测试并清除，位至多搬一次，
与并发注入/flush 交错时不丢不重；`ISENABLER` 跳过 OFF vCPU，不会忙等；`ICPENDR` 不越界；
`vgic_inject_spi` 的其他调用方只有搬移本身；测试在旧实现和“搬移失效”时都会失败。发现与处理：

1. **I1** 改路由时留在旧 vCPU LR 里的 SPI，若该 vCPU 之后 CPU_OFF 会丢失（电平线随之失效）。
   本片之前所有 SPI 都在不会热插拔的 vCPU0 上，所以是新暴露的。**处理**：写入 spec「不做」，代码
   加 `ponytail:` 注释（上限：无 guest CPU 热插拔；触发：热插拔或 RK3588 bring-up）；纠正“只有
   active 留在原处”的注释。
2. **M2** vCPU1 计数器可能被“43 两次、44 丢失”骗过。**已修**：改为位掩码，要求 = 3。
3. **M3** `vuart.c`、`vgic_v3_mmio.c` 文件头仍说 vCPU0 / 单 vCPU。**已修**。
4. **M1**（`ISENABLER` 刷新全部 vCPU 无专门覆盖）、**M4**（并发改路由的残留位，仍会送达）：写入 spec「不做」。

## 已知缺口

- spec「不做」各项；EOI → `virq_eoi` 电平重采样随 H-228，vtimer 进分配器随 H-236。

## 度量

派发 subagent 1 次（关卡② 评审）；评审打回 0 次（PASS 附 2 条当场修复）；Linux gate 3/3。
