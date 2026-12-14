# virtio-blk 的 I/O worker：切片报告

> 日期：2026-12-14。DM-008 virtio-blk（Jira HV-90，重开）。设计见 [spec](../superpowers/specs/2026-12-14-vblk-worker.md)。subagent 分派试行（HV-297）的第 3 个切片。

## 改了什么

| commit | 内容 |
|---|---|
| `aac88a3f` | virtio-blk 的 `preadv`、`pwritev` 和 `fdatasync` 移到一个 worker 线程，按 FIFO 执行。 |
| `0801ac7f` | host 测试和两个 Linux gate 镜像的重新 pin。 |

### `aac88a3f` 的实现

- **请求流转**：
    - 64 个请求槽（等于环大小），由 `put`、`run`、`get` 三个计数器管理。
    - 完成后写 eventfd，由 DM 主循环的回调执行 `vq_relchain` 并发中断。
    - vq 只在主线程碰。
- **复位**：先等 worker 空闲，再丢弃还没交回的完成；worker 在复位后继续存在。
    - DM 拆 VM 时，先 `virtio_reset_all()`，再清零 guest RAM，所以 worker 不会往已经释放的内存里写。
- **信号**：worker 创建时屏蔽全部信号（ADR-0040）。否则发给整个进程的 SIGTERM 可能落到 worker 上，主线程的 ppoll 收不到，DM 就停不下来。
- **槽满**：只有出错的驱动才会让槽满。这时记一条日志、计一次 error，先把已完成的请求交回，再同步执行这一条，不丢请求，也保持顺序。
- **两条 `shortcut:`**：
    - 只有 1 个 worker（ACRN 是 8 个）；
    - 只有设备复位才会排空，`QUEUE_READY=0` 不会。
- **构建**：`dm` 和 `dm-x86` 静态链接时加 `-pthread`。
- **fd 事件源**：DM 挂上全部设备时正好 14 个，等于 `DM_FD_SOURCES`，所以上限不变。

### `0801ac7f` 的测试

- **host 测试**：215 条断言，原来是 143 条。新用例覆盖：
    - notify 时立即返回；
    - 完成要等回调，并且 eventfd 被读空；
    - 写、flush、读按顺序完成；
    - 复位要等在途请求做完；
    - worker 线程屏蔽了 SIGTERM 和 SIGINT；
    - 槽满时走同步路径并保持顺序。
- **重新 pin 的镜像**（DM 都从本分支重编）：
    - arm64 initramfs：6a798d6c；
    - x86 initramfs：75c39e06。

## 验证

- **门禁** @`0801ac7f`，测试专家 subagent 独立跑，全部 rc=0：host-test、test-linux、test-x86（svm）、test、vmx、rk3588 build。另外跑了 `test-x86-dm`，svm 和 vmx 都是 rc=0。镜像里的 DM 与本提交编出的逐字节一致。
    - **arm64 VM2**：`vm2 vda reads 113 writes 24 flushes 1 errors 0`。ext2 挂载、chroot md5、2 MB 拷贝经过重挂载和重启后都完好；VM2 重启后回到 shell，关机后 DM 退出码为 0。
    - **x86 VM2（virtio-pci）**：svm 下 `vda reads 102 writes 26 flushes 11 errors 0`，vmx 下 `vda reads 102 writes 39 flushes 11 errors 0`。两种都是重启后回到 `/init`，关机时 DM 退出码为 0。
- **sanitizer**（host 测试）：ASan+UBSan 干净；TSan（`setarch -R`）跑 20 次，没有一条告警。
- **研发自测**：循环 50 次，0 次失败。

## 独立检查发现的问题

**审查第 1 轮结论 FAIL**，下面几条都已修复：
- **major，信号掩码**：worker 线程会接到 SIGTERM，DM 有一定概率停不下来。
- **major，x86 没有覆盖**：x86 gate 的镜像没有重新 pin，`gates.sh` 也不跑 `test-x86-dm`，所以 x86 上异步完成这条路径完全没被验证过。
- **minor，槽溢出没有测试**：补上之后，这条测试又抓到一个真问题：同步执行的那条请求会抢在 64 条已完成的请求前面写进 used 环。
- **minor，`QUEUE_READY=0`**：只在代码里记下这个限制，没改。

**复审结论 PASS with minors**：两条 nit，都接受不改。

## 已接受的差异

- **只有 1 个 worker**：多个 worker 并行需要 flush 屏障，要等吞吐成为瓶颈时再做（`shortcut:`）。
- **`QUEUE_READY=0` 不排空**：Linux 关队列前会先复位设备（`shortcut:`）。
- **fd 事件源用满**：14 个已经用完，下一个要注册事件源的设备会在初始化时得到 `-ENOSPC`，到时再调大上限。
- **门禁不跑 `test-x86-dm`**：`gates.sh` 本身不包含它，改 x86 DM 的切片需要单独跑。

## 试行度量（HV-297）

1. **新派 subagent：4 次**（RED、GREEN、门禁、审查），另有 3 次续接（问进度、修复轮、复验和复审）。
    - token（累计）：RED 约 101k，GREEN 约 148k，门禁约 70k，审查约 142k。
2. **主会话上下文压缩**：本片没有。
3. **独立检查发现、研发自测没发现的问题**：
    - 审查第 1 轮：2 个 major、2 个 minor；
    - 修复时补的溢出测试又抓到 1 个顺序问题。
    - 门禁：0 个。
4. **墙钟**：约 2 小时 40 分钟，其中两轮全量门禁约 1 小时 20 分钟。超出了 2 小时的时间盒，主要是修复轮之后重跑全量门禁。
