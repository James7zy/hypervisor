# DM-007：virtio-console 后端 —— 切片报告（DM-Core 静态部分出口）

> 日期：2026-12-01。Linear [H-155](https://linear.app/jamestam/issue/H-155)（批次 DM-Core 静态部分的最后一张票）。
> 设计见 [spec](../superpowers/specs/2026-12-01-dm007-virtio-console-design.md)，原理见 [devlog](../devlog/2026-12-01-dm007-virtio-console.md)。

## 交付

| commit | 内容 |
|---|---|
| `da82b0d` | host `virtio_console_test`（经 virtio-mmio 寄存器驱动：标识与空配置、先发后收 / 先收后发、跨缓冲、方向错误、复位、溢出丢弃）；Linux gate 的 DM-006/ARM + DM-007 步骤（两个设备 ACK、绑定 console、hvc0 读回、计数） |
| `a9fe233` | `hw/virtio_console.{c,h}`、`--vcon`、停止时的 `hvc0` 计数行；VM1 设备树第二个 `virtio,mmio` 节点；guest 内核 `VIRTIO_CONSOLE=m`；`tests/linux-gate.sha256` 第 1、2 行 |

## 验证

- RED（测试提交，旧实现）：`build/host/virtio_console_test` 无法构建（后端源文件不存在）。
- 首轮 Linux gate（`8d48bba`）：失败（评审在 `/tmp/linux-xvm.log` 里看到 `head: /dev/hvc0: No such file or
  directory`）——gate 命令本身有错，见关卡② B1；2-strike 的第 1 次修复。
- GREEN（`a9fe233`，`build/test-*` 清空后从零构建）：`make test-linux` 连跑 3 次 `Linux XVM PASS`，三次都是 hvc0 读回
  `hvc-echo-ok`、`hvc0 tx 12 rx 12`、`io_req 122 unhandled 0 hsm 122`；`make host-test` 全绿（`virtio_console_test` 90 项）；
  `make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）。

## 关卡②（`REVIEW.md`，R1）

结论 changes requested（1 blocking），后端本身无问题：

1. **blocking B1** gate 步骤两处错：`&` 让整串 `&&` 进了后台，`head` 在 `/dev/hvc0` 创建之前就跑了；而且 hvc 的
   tty 带 `TTY_DRIVER_RESET_TERMIOS`，单独的 `stty -F` 在最后一次关闭时就被复位，即使顺序对了，tty 回显也会让
   回环端口无限反射。**已修**：`{ stty raw -echo; (…echo…) & timeout 10 head -n1; } < /dev/hvc0`，同一个 fd 贯穿；
   断言改为读回的行完全相等、`tx = rx = 12`；spec 同步改写。
2. minor：`VIRTIO_ID_CONSOLE` 本地定义，改用 `<linux/virtio_ids.h>`。**已改**。
3. nit：条件格式串的 `printf` 改成普通分支。**已改**。

审查确认：队列编号、feature、配置空间与 Linux 6.12 非多端口路径一致（不读配置；探测时约 64 次 receiveq 通知，
每次都是空投递；hvc 打开时不写）；`put_chars` 忙等 `virtqueue_get_buf` 安全，因为 DM 在 QueueNotify 的退出里
同步完成发送；`transmit`/`deliver` 的拷贝都有界、跨链部分填充的长度正确、方向错误不读写；没有 guest 能触发的
挂起、崩溃或越界；两个设备的中断线（97、98）分开，边沿脉冲合并无害；放宽“恰好 8 个请求”有理由；内核配置
只多了 `HVC_DRIVER`、`VIRTIO_CONSOLE`，两条 sha256 与镜像一致。

## DM-Core 静态部分出口

VM1 的 `/dev/hvc0` 由 VM0 用户态 DM 提供，回显正确——见上面的 gate 结果。这条链路第一次走全：VM1 MMIO →
hypervisor 转发 → HSM → DM → virtio-mmio → console 后端 → 经对端 RAM 窗口读写 VM1 的 virtqueue → `SET_IRQLINE`
脉冲 → VM1 中断处理 → 读回。

## 已知缺口

- 端口是回环；接 pty / 交互输入（DM 输入线程与队列锁）归 DM-011。
- 静态 VM1 的启动顺序：DM 必须先附着，VM1 才能加载 virtio 驱动（否则 vCPU 阻塞）；DM 崩溃恢复 H-245。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（1 blocking + 1 minor + 1 nit）；gate 修复 1 次（gate 命令，未触发
2-strike）；Linux gate 3/3。
