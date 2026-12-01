# DM-006/通用：virtio 核心 —— 切片报告

> 日期：2026-12-01。Linear [H-230](https://linear.app/jamestam/issue/H-230)（父票 DM-006 / H-153，批次 DM-Core 静态部分）。
> 设计见 [spec](../superpowers/specs/2026-12-01-dm006-virtio-core-design.md)，原理见 [devlog](../devlog/2026-12-01-dm006-virtio-core.md)。

## 交付

| commit | 内容 |
|---|---|
| `202d2c2` | host `virtio_test`（假 guest 内存）：feature 协商与 FEATURES_OK 之后不可改、复位、队列启用失败（含重新启用失败）、split ring 链、回退、used 环与通知、NO_INTERRUPT、EVENT_IDX 两个方向、间接描述符、越界 / 环过长 / 未映射 / 超长链 / 自环 |
| `6fa6453` | `virtio.{h,c}`（基座）、`third_party/acrn/devicemodel/virtio_vq.c`（vendor 自 ACRN `14d244b99`，5 处改动见文件头）、`vmmapi` 的 `paddr_guest2host`（暂返回 NULL，H-246）、`NOTICE`、`make dm`、`tests/linux-gate.sha256` 第 2 行 |

## 验证

- RED（测试提交，旧实现）：`build/host/virtio_test` 无法构建（`devicemodel/core/virtio.c` 不存在）。
- 评审前全量 gate（`37b0b34`）：`make host-test` 全绿；`make test-linux` 3/3；`make test` 30 个 ALL PASS +
  arch boundary PASS，唯一 FAIL 是 pause-fault 的受控红。
- GREEN（`6fa6453`，评审修复后，`build/test-*` 清空后从零构建）：`make host-test` 全绿（`virtio_test` 50 项）；
  `make test-linux` 连跑 3 次 `Linux XVM PASS`（DM-001、DM-010 步骤不变）；`make test` 30 个 ALL PASS +
  arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）。
- 本片不改 gate 步骤：virtio 代码进了 `hyper-dm`，但在 H-246 之前没有设备使用它；Linux gate 证明它不破坏
  DM-001 / DM-010 的路径。

## 关卡②（`REVIEW.md`，R2：guest 与 DM 共享环的内存序、信任边界上的描述符解析）

结论 changes requested；以下问题在 H-246 打开 guest 内存映射之前都是潜在的，全部在本片修掉：

1. **major M1** guest 可在校验与使用之间改写描述符：上游校验映射后又读一次 `len`（直接描述符），间接表的
   `n_indir` 与映射长度来自两次读取。**已修**：每个描述符先拷进局部变量再校验、使用；写进文件头第 5 处改动。
2. **major M2** 对已启用的队列重新启用失败时指针清空但 `enabled` 仍为 1，下次取链解引用 NULL，guest 可让
   DM 崩溃。**已修**：进入时先置未启用；加了重新启用失败的测试（原有两条 `!enabled` 断言因为 `setup()`
   清零而不可能失败）。
3. minor：vendor 文件缺 SPDX 行。**已补** `BSD-2-Clause`，`NOTICE` 写明分发二进制时须附许可全文。
4. minor：“自环”用例实际是因 iov 溢出失败。**已改**：拆成“链长于 iov[]”与“自环（iov 足够大，撞 512 上限）”两条。
5. minor：FEATURES_OK 之后仍接受 feature 写入。**已修**并加断言。
6. minor：复位回调顺序与 ACRN 相反，vendor 的后端会无限递归。**已改为 ACRN 顺序**：后端的 `reset` 调
   `virtio_reset_dev()`。
7. minor：配置变更通知、`VIRTIO_ISR_CONFIG`、`config_generation` 没有使用者。**已删**（ponytail）。
8. minor：每队列最大长度、DRIVER_OK 门控、上游留下的宽松处。**记入 spec 的 DM-006/ARM / DM-007 清单。**

审查确认：vendor 代码与上游的差异恰为声明的改动；三处屏障在 arm64 上正确且足够；环尺寸计算、2 的幂检查、
FEATURES_OK 校验正确；BSD-2-Clause 与仓库 BSD-3 兼容；Strategy（`virtio_ops`）与 Bridge（`virtio_transport`）
恰当，没有多余的层。

## 已知缺口

- `paddr_guest2host` 返回 NULL：H-246（XL-017）。
- 每队列锁（单线程）；packed ring、legacy 不做。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（2 major + 6 minor 全部处理）；gate 修复 0 次；Linux gate 3/3（两轮各 3/3）。
