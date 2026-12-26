# HSM-007/通用-b：DM 崩溃恢复 —— 设计

> 2026-12-02。Linear [H-245](https://linear.app/jamestam/issue/H-245)（父票 HSM-007 / H-148，批次 DM-Core 动态部分的第一张）。
> 承接 [HSM-007 DM 交接设计](2026-12-01-hsm007-dm-handoff-design.md) 的 `ponytail:`。

## 目标

DM 拿着请求时崩溃或被 `kill -9`，被阻塞的 vCPU 不再卡到 Service VM 重启：新的 DM 附着同一 VM 后接着服务这些请求。

## 所有权模型

- `consumer.dm_file`：附着（ATTACH）的 DM 的 `struct file`；只在消费者运行时非空。
- `consumer.owner[slot]`：WAIT 把槽交出去时记下拿走它的 fd；`owner[i] != NULL` 当且仅当 `in_dm` 的第 i 位置位。
- **WAIT** 只接受 `dm_file`（否则立刻 EPERM，不先睡到下一个请求）；**COMPLETE** 只接受 `owner[slot]`（否则 EPERM）。
- **`release()`**（fd 关闭，含进程崩溃）：在消费者锁下把这个 fd 拥有的 `in_dm` 槽放回 `ready`；若它就是 `dm_file`，
  清空它——消费者继续运行、处于“未附着”状态，内核线程照常收新请求。
- **接管**：消费者在运行、是 DM 模式、未附着、且 vmid 相同 → ATTACH 直接接管，不重启消费者。

```mermaid
stateDiagram-v2
    [*] --> 附着: ATTACH(vmid)
    附着 --> 附着: WAIT（记属主）/ COMPLETE（查属主）
    附着 --> 未附着: DM 的 fd 关闭（kill -9）：持有的槽回 ready
    未附着 --> 附着: 同一 vmid 的新 ATTACH 接管
    附着 --> [*]: STOP（无欠账）
    未附着 --> [*]: STOP（无欠账；有欠账则 EBUSY，只能靠新 ATTACH 排空）
```

> 2026-12-26 补：“未附着 → STOP”只剩附着过它的 fd 能做；实际是新 DM 先 ATTACH 接管再 STOP。别的 fd 回 `EPERM`，见 [HSM 随机测试](2026-12-26-hsm-ioctl-fuzz.md)的“消费者归属”。

## 语义与已知限制

- **至少一次**：放回队列的请求可能已被死去的 DM 部分模拟过（例如写已经作用到设备上），新 DM 会再处理一次；
  对幂等的读写无影响，对有副作用的设备寄存器由设备模型自己承担。
- 新 DM 不继承旧 DM 的设备状态（virtqueue 位置等）：恢复的是“vCPU 不卡死”，不是设备状态。
- 所有权跟着 `struct file` 走而不是进程：fork 或经 socket 传出去的 fd 会让所有权继续存活。
- 不自动重启 DM（ticket 的“不做”）。

## 设计模式

- **复用**：沿用 HSM-007 已有的“槽位位图 + 消费者锁”状态机，只加属主一列；`release()` 是 VFS 本来的资源回收钩子。
- **放弃**：引用计数的“请求对象”（Proxy / Handle）——槽位数固定且很小，一个指针数组就够。

## 验收

- Linux gate（DM-010 之后一步）：带 `--hold` 的 DM 拿走 VM1 的 probe 不应答；另一个 fd 的 COMPLETE 返回 EPERM；
  `kill -9` 后新 DM 附着、服务同一个请求，VM1 的 probe 返回 0（只看重启之后的输出）。
- RED：旧模块下另一个 fd 的 COMPLETE 成功（`steal rc 0`），用例失败。
