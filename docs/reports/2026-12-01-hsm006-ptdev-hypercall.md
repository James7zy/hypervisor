# HSM-006：直通中断配置下发 —— 切片报告

> 日期：2026-12-01。Linear [H-140](https://linear.app/jamestam/issue/H-140)（批次 HSM-Core）。
> 设计见 [spec](../superpowers/specs/2026-12-01-hsm006-ptdev-hypercall-design.md)，原理见 [devlog](../devlog/2026-12-01-hsm006-ptdev-hypercall.md)。

## 交付

| commit | 内容 |
|---|---|
| `555e171` | host `hypercall_test` 的 `test_ptdev`（角色、参数、回滚、错 VM 释放、Service 自绑）；irqinj 改走正式 hypercall，`ptdev_hook.h` 只留 op 2/3；hcall 场景与 Linux gate 期望 ABI 0.6；`hsm_test 0 ptdev`（每步用 IRQ_OWNER 读回所有权） |
| `5017a43` | `HC_PTDEV_ASSIGN` / `HC_PTDEV_RELEASE`（`0x0404`/`0x0405`，只给 Service VM）、ABI 0.6；HSM `SET/RESET_PTDEV_INTR`；`hc_ptdev_assign` 的 `ponytail:`（设备级归属）；`virq.c` 注释改指向；`tests/linux-gate.sha256` 第 2 行 |

## 验证

- RED（测试提交，旧实现）：irqinj 在第一步绑定处失败（`0x87000404` 未知号）。
- 实现首轮（评审前）：host 全绿、irqinj ALL PASS、x86 桩可链接、Linux gate 单跑通过（ptdev 步骤 ok）。
- GREEN（最终提交 `5017a43`，`build/test-*` 清空后从零构建）：`make host-test` 全绿（`hypercall_test` 187 项）；
  `make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）；
  `make test-linux` 连跑 3 次 `Linux XVM PASS`（含 `hsm_test 0 ptdev` 断言与 ABI 0.6；io_req 往返 293 / 383 / 398 µs）。
- ADR-0034 号码表追加 `0x0404`/`0x0405` 一行。

## 关卡②（`REVIEW.md`，R2 偏 R3：Service VM 在生产构建里可达的物理 GIC 配置路径）

结论 changes requested，无 blocking：

1. **major**：Service VM 能绑走另一个 VM 设备窗口的 SPI（如 VM1 virtio-mmio 的 56–63），bind 会改它的物理
   group/priority/trigger/IROUTER。所有权表只有 EL2 的启动认领，没有设备归属。**架构师决定记缺口**：Service VM
   在 ACRN 模型里是受信配置者；ACRN 的设备先分配再绑中断的校验随 HSM-009（直通设备管理）落地。spec「不做」+
   `hc_ptdev_assign` 的 `ponytail:`。不走“启动时认领各 VM 设备窗口 SPI”：那会让所有权表兼任设备归属表，
   与 HSM-009 的设计重叠。
2. minor：host 测试缺过宽 vmid、错 VM 释放、Service 自绑与虚拟线冲突回滚。**已补**（host 187 项断言）。
3. minor：Linux gate 只看返回码。**已改**：绑定后、被拒的 PPI 23、解绑后都用 IRQ_OWNER 读回。
4. minor：`virq.c` 的 ponytail 指向本片却没做、HV-019/ARM spec 仍写 op 0/1、spec 未提交。**已修**。

审查确认无问题的点：EL2 自用号全部已认领（arm64 bind 拒绝 SGI/PPI/1020+，失败时两边认领都回滚）；被 vuart、
DM、upcall（96）占用的线 `virq_claim` 失败；u64 参数截断前校验；释放要求同一 VM；ioctl 结构 4×u32 无填充；
无残留 0.5 期望。

## 已知缺口

- 设备级归属校验（上 1，HSM-009）；MSI 直通；DM 中断线回收（VM 重置 HV-027）。
- H-243（arm64 电平 EOI resample）不受本片影响，仍开放。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（minor 全修，major 记缺口）；gate 修复 0 次；Linux gate 3/3。
