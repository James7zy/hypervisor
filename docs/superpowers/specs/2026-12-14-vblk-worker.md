# virtio-blk 的 I/O worker（仿 ACRN block_if）

> 日期：2026-12-14。Jira：DM-008 virtio-blk（Jira HV-90，重开）。范围锁和时间盒（约 2 小时）见该 issue 2026-12-14 的决定评论。

## 背景

`devicemodel/hw/virtio_block.c` 在 DM 唯一的线程里同步执行 `preadv`、`pwritev` 和 `fdatasync`，头注释里有一条 `ponytail:` 记着这个限制。

- DM 主循环（`dm.c` 的 ppoll）同时服务 USB 直通、tablet、virtio-net/vhost 控制面和 io_req。一次慢的文件 I/O 会把它们全部卡住，`fdatasync` 尤其慢。
- x86 的 virtio-pci 上，blk 的 notify 走 io_req。vCPU 要等整个文件 I/O 做完才继续。
- ACRN 的做法：`block_if.c` 用 `BLOCKIF_NUMTHR` 个 worker 线程处理请求队列，完成回调再交回设备。

## 设计

### 模式

- **Producer–Consumer**：主线程是生产者，worker 是消费者。
- **Command**：一条请求打包成一个对象。
- 完成走 DM 现有的 fd 事件源（`dm_add_fd`），相当于 Observer。不另造事件机制。

### 数据流

| 步骤 | 线程 | 做什么 |
|---|---|---|
| 1 | 主 | `qnotify` 照旧从 vq 取链，校验状态字节所在的段（逻辑不变），把 `{idx, iov, flags, n}` 放进一个固定大小的请求槽，交给 worker 后立即返回。 |
| 2 | worker | 取一条请求，执行现有的 `do_request`（逻辑不变），把状态字节写进 guest，记下 `wrote`，然后把请求放进完成队列，写一次 eventfd。 |
| 3 | 主 | eventfd 的回调排空完成队列，逐条调用 `vq_relchain(idx, wrote + 1)`，最后调用一次 `vq_endchains`。 |

### 约束

- **vq 只在主线程碰**：`vq_getchain`、`vq_relchain` 和 `vq_endchains` 都只在主线程调用。worker 只读写 iov 指向的 guest 内存和磁盘文件。2026-12-26 补：worker 改为只对自己的 256 KiB bounce buffer 做 I/O，在锁下、代际相符时才与 guest 内存互拷；状态字节由主线程在应答时写，见[主循环不等慢后端](2026-12-26-dm-loop-stall.md)。
- **请求槽数 = 环大小 `VTBLK_RINGSZ`**：同一时刻在途的链不会超过环大小，所以槽不会满。万一真满了，按 bug 处理：记日志，计 `errors`，然后在主线程同步执行，绝不丢请求。2026-12-26 补：~~在主线程同步执行~~ 旧代际的请求可能还占一个槽，所以槽会满；满了链留在环上，等一个槽空出来再取，见[主循环不等慢后端](2026-12-26-dm-loop-stall.md)。
- **一个 worker，FIFO**：写、读和 flush 按 guest 提交的顺序执行，flush 的语义自然成立（flush 之前的写都已经完成）。
    - 不采用 ACRN 的 8 线程。多线程要处理 flush 屏障和同一扇区的乱序，这超出本片的范围锁。
    - 本片用 `shortcut:` 记下这个上限。
- **复位必须排空**：
    - DM 拆 VM 时（`launch.c` 的 teardown），先调 `virtio_reset_all()`，然后清零并解除映射 guest RAM；guest 自己复位时也走 `virtio_reset_all()`。
    - 所以 blk 的 `reset` 回调要先等 worker 空闲、完成队列排空（丢弃，不再 relchain），再调 `virtio_reset_dev`。
    - 否则 worker 可能在内存释放之后还往 guest RAM 里写。
    - 2026-12-26 补：~~先等 worker 空闲~~ 不再等：后端文件不返回时主循环会一直停住。复位与停队列换代后立即返回（最多等一次 memcpy），worker 只在代际相符时才碰 guest 内存，见[主循环不等慢后端](2026-12-26-dm-loop-stall.md)。
- **计数**：`reads`、`writes`、`flushes` 和 `errors` 由 worker 修改，主线程在退出时读取（`virtio_block_counts`）。
    - 要么放在锁里，要么改成 worker 写、主线程只在排空之后读。实现者在 commit 里说明选了哪种。
- **fd 源上限**：`dm.c` 的 `DM_FD_SOURCES` 是 14。实现者要数清楚 gate 里最多同时挂多少个源（`--vcon --vblk --vnet --vrnd`、USB 等），确认多一个 eventfd 不会越界。必要时加大，并在 commit 里说明。
- **线程**：DM 是 `-static` 链接的 glibc，可以用 `pthread`。worker 在 `virtio_block_init` 里创建；在 DM 退出路径上 join，或者 detach 后保证退出前已经排空（选一种并说明）。
    - host 测试链接时要加 `-pthread`。

### 不做

- 多 worker 并行。
- discard 和 write-zeroes。
- 多盘。
- `io_uring` 或 AIO。
- 把同样的 worker 推广到其他设备。

## 验收

1. **host 测试**（`tests/host/virtio_block_test.c`，RED 先写）。
    - 用一个可以控制的阻塞点（例如测试替身包住 `preadv`，或者把磁盘换成 FIFO）证明：
        - **qnotify 立即返回**：返回时 used 环没有前进，也没有注入中断；
        - **完成在后**：放开阻塞点、调用完成回调之后，used 环前进，中断注入一次，状态字节正确；
        - **顺序**：一次 kick 提交的写、flush、读，按提交顺序完成，读到的是刚写进去的数据；
        - **复位排空**：有请求在途时复位，复位要等这个请求做完才返回；复位之后完成回调不再推进 used 环。
    - 现有断言全部保留。
    - 在 sanitizer（`-fsanitize=address,undefined`）和 `-fsanitize=thread` 下各跑一次，结果写进报告。
2. **Linux gate**：VM2 的 vblk 场景不回退，包括 ext2 挂载、chroot、2 MB 拷贝、md5 和 `vda reads/writes/flushes errors 0` 计数。
3. **全量门禁**：`gates.sh` 全部 rc=0。x86 的 virtio-pci blk 也走同一份代码。

## RED 之后补定的接口（2026-12-14）

- **eventfd**：
    - 回调必须读空 eventfd，否则 DM 的 ppoll 是电平触发，会空转；可以复用 `dm_drain_event`。
    - 事件源注册后默认是关的，要调 `dm_enable_fd(fd, 1)` 打开。
- **复位后**：`vq->used` 会变成 NULL，所以复位后再被调用的回调必须什么都不做，否则会崩溃，不只是 used 环多前进一格。
- **注册顺序**：`dm.c` 没有注销接口，所以 eventfd 等 `virtio_attach` 成功之后再注册，失败路径上就不会留下没人处理的事件源。
- **状态字节不合法的链**：仍在 qnotify 里同步应答，因此可能比在途请求先出现在 used 环上。virtio 规范允许乱序完成，接受。
- **pthread**：DM 的 `dm` 和 `dm-x86` 构建规则要确认两套交叉工具链静态链接 pthread 都正常，必要时加 `-pthread`。
- **TSAN**：在本机要用 `setarch -R` 运行，否则 TSAN 报 "unexpected memory mapping"。
