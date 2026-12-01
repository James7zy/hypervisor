# HSM-007/通用：io_req 交给用户态 DM —— 切片报告

> 日期：2026-12-01。Linear [H-221](https://linear.app/jamestam/issue/H-221)（父票 HSM-007 / H-148，批次 HSM-Core）。
> 设计见 [spec](../superpowers/specs/2026-12-01-hsm007-dm-handoff-design.md)，原理见 [devlog](../devlog/2026-12-01-hsm007-dm-handoff.md)。

## 交付

| commit | 内容 |
|---|---|
| `a252233` | `hsm_test 0 dm N`（DM 模式：ATTACH → WAIT → 模拟测试设备 → COMPLETE，最后带重试的 STOP）、`hsm_test 1 rtt N`；Linux gate 后台跑 DM、VM1 测往返 |
| `5a8b8c2` | HSM：`IO_REQ_ATTACH/WAIT/COMPLETE`；消费者 DM 模式（`ready` / `in_dm` 位图、`dm_wq`）；COMPLETE 在消费者锁下；STOP 与模块退出用 `hsm_io_outstanding()`；`tests/linux-gate.sha256` 第 2 行 |

## 验证

- RED（测试提交）：`hsm_test` 编译失败（新 ioctl 不存在）——只证明接口缺失。
- 实现首跑 Linux gate：后台命令写成 `cmd &`，gate 包装追加 `; rc=$?` 后成了语法错误；改为子 shell `( … & )`。
- GREEN：host 与 `make test` 跑在 `9524fc1`（从零构建；评审修复不涉及 hypervisor）：`make host-test` 全绿；
  `make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）。
  `make test-linux` 连跑 3 次 `Linux XVM PASS`，三次用的是**带评审修复的** HSM 镜像（`adf0ef38…`，即最终提交）。
- 最终提交 `5a8b8c2`（第二轮修复：WAIT 持锁认领）：`make test-linux` 再连跑 3 次 `Linux XVM PASS`
  （往返 409 / 413 / 314 µs）；hypervisor 未变，host 与 `make test` 的结果沿用。
- **io_req 往返（QEMU TCG 参考值）**：三次分别 468 / 354 / 375 µs 每请求。这是“每请求墙钟时间”，含 VM1 侧
  `ioremap`/`iounmap` 与 ioctl、两次 VM 切换、upcall 与 DONE，属上界；对比 HSM-007/ARM 之前的 1 ms 轮询粒度。

## 关卡②（`REVIEW.md`，R2：guest 驱动内的并发与共享状态）

结论 changes requested，全部当场处理：

1. **major** 同一槽的并发 COMPLETE（`test_bit` 与 `clear_bit` 非原子）：可能把陈旧数据交给已被复用的槽、发两次
   DONE，或在 STOP 解除映射后写页导致 Service VM oops。**已修**：COMPLETE 在消费者锁下执行。
2. **major** DM 的 STOP 紧跟最后一次 COMPLETE，与内核线程的 DONE 竞争（EBUSY），gate 会偶发失败。
   **已修**：`dm_cmd` 对 EBUSY 有界重试。
3. minor：`hsm_io_outstanding` 的读序（加 `smp_rmb`）；`running` 用 `WRITE_ONCE`；模块退出改查全部未了结请求；
   COMPLETE 的 kick 改为 `smp_mb` + `WRITE_ONCE`；`rtt 0` 除零；gate 断言带输出。**已修**。
4. minor：spec 里“DM 崩溃与内核模式一致”不对——槽不记录属主，DM 拿着请求死掉会让该 vCPU 一直阻塞。
   **记缺口**：spec「不做」+ 代码 `ponytail:`，触发条件 DM-001。
5. 修复后的增量复审：确认以上全部修复正确（含 COMPLETE 持锁与 STOP 的 `kthread_stop` 无死锁：内核线程与 ISR
   都不拿该锁；kick 的 `smp_mb` 对上线程侧的 `smp_store_mb` 正是 R 型所需），但**新发现 1 条 major**：两个
   WAIT 争同一槽时，输家的 `clear_bit(in_dm)` 会抹掉赢家的认领，赢家 COMPLETE 失败、vCPU 卡住、STOP 可能在
   它读页时解除映射。**已修**：WAIT 在消费者锁下认领并读槽。minor：gate 的 `sleep 1` 与 STOP 重试上限
   （约 1 s）相当，改为 `sleep 2`。

## 已知缺口

- DM 崩溃 / 任意 fd 可 COMPLETE（上 4）；多 DM 客户端与按地址分发（DM-010）；ioeventfd（HSM-010）。

## 度量

派发 subagent 2 次（关卡② 审查 + 增量复审）；打回 2 次（两轮各 1 条以上 major，均当场修复）；Linux gate 3/3（两轮各 3 次）。第二轮修复照评审给出的最小修法实现并经 gate 验证，架构师裁定不再做第三轮复审。
