# HSM-007/ARM：io_req upcall 中断 —— 切片报告

> 日期：2026-12-01。Linear [H-229](https://linear.app/jamestam/issue/H-229)（父票 HSM-007 / H-148，批次 HSM-Core）。
> 设计见 [spec](../superpowers/specs/2026-12-01-hsm007-arm-upcall-design.md)，原理见 [devlog](../devlog/2026-12-01-hsm007-arm-upcall.md)。

## 交付

| commit | 内容 |
|---|---|
| `da3a549` | Linux gate：VM0 的 `hsm-upcall` 中断计数 ≥ 2；`data_abort_test`：每次转发恰好一次 upcall 脉冲、发布失败时没有 |
| `eb7808d` | `vm_config.upcall_irq` + `BOARD_HSM_UPCALL_IRQ` 96（x86 桩为 0）；`VIRQ_SRC_HV`；`vm_init` 认领；`vm_service_upcall()`；`mmio_forward` 在发布 + 阻塞后调用；DTS `hsm` 节点；HSM `request_irq` + 等待队列（按进度重扫、`smp_store_mb` 清 kick）、无 upcall 线时 START 返回 `-ENODEV`；`tests/linux-gate.sha256` 第 2 行 |

## 验证

- RED（测试提交，旧实现）：Linux gate `grep hsm-upcall /proc/interrupts` 无输出而失败。
- 第一次实现（Linux gate 单跑）卡在 VM1 的 io_req 探测：HSM 处理完请求后要在**下一轮扫描**才发 DONE，
  而它已转入等待、不会再有 upcall。临时打印确认 upcall 已送达 VM0 的 ISR 后定位；修复为“一轮有进展就再扫”。
- 第一次全量 gate（`4c883f3`）：Linux 3/3 通过，但 `make host-test` 与 `make test` 构建失败——`data_abort_test`
  链接了调用 `virq_pulse` 的 `vm.c` 却没有桩，x86 桩板没有 `BOARD_HSM_UPCALL_IRQ`。我之前的 host 自查只数
  `FAIL` 行、没看退出码，漏掉了链接错误；已改为看退出码。修复后重跑（2-strike 的第 1 次修复）。
- GREEN（`2c3b85a`，`build/test-*` 清空后从零构建）：`make host-test` 全绿（data_abort 877 项）；`make test`
  30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期，`mmio_fwd` 通过）；
  `make test-linux` 连跑 3 次 `Linux XVM PASS`——这三次用的已是带 `smp_store_mb` 修复的 HSM 镜像。
- 最终提交 `eb7808d` 与 `2c3b85a` 的差别：HSM 的一行屏障（Linux 三次已覆盖）、hypervisor 里一段注释、
  sha256 pin；hypervisor 产物相同。

## 关卡②（`REVIEW.md`，R2：vGIC 注入、中断上下文、并发）

审查结论 changes requested：

1. **major**：消费者先 `WRITE_ONCE(kick, false)` 再读槽，存储可能晚于后续加载可见（store-buffer），与 ISR 的
   `kick = true` 交错时丢掉唤醒，请求挂起直到下一个 upcall。**已修**：`smp_store_mb`。修复后做了增量复审。
2. minor：未使能的 upcall 线让 Service VM 的 WFI 无法阻塞（空转不挂死）。**记缺口**：spec「不做」+ 代码 `ponytail:`。
3. minor：gate 证明 upcall 送达并能唤醒，区分不了“既轮询又收中断”。**记入 spec**；不轮询由代码保证。
4. minor：ADR-0033 来源列表与 `vgic-injection.md` 未提 `VIRQ_SRC_HV`。**已补**。

## 已知缺口

- 上述 2、3；交给用户态 DM 与往返时延：HSM-007/通用（H-221）。

## 度量

派发 subagent 2 次（关卡② 审查 + 增量复审）；打回 1 次；gate 修复 1 次（未触发 2-strike）；Linux gate 3/3。
