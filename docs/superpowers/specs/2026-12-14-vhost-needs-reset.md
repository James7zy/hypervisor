# vhost 启动失败时告诉 guest：DEVICE_NEEDS_RESET

> 日期：2026-12-14。DM-023 vhost 后端接入（Jira HV-69）的已知缺口，见 [virtio-net vhost 报告](../../reports/2026-12-14-virtio-net-vhost.md)的“vhost 启动失败时 guest 不知道”。时间盒约 1.5 小时。

## 背景

- vhost-net（`virtio_net.c` 的 `net_status`）和 vhost-vsock（`virtio_vsock.c` 的 `vsock_status`）在 guest 写 DRIVER_OK 时启动 vhost。
- 启动失败时（`vhost_dev_start`、`VHOST_NET_SET_BACKEND` 或 `VHOST_VSOCK_SET_RUNNING` 出错），DM 只往 stderr 写一行，然后停掉 vhost。设备仍停在 DRIVER_OK，队列没人服务，guest 的网络或 vsock 就此静默。
- virtio 1.x 2.1.2：设备进入无法恢复的错误时，应置 `DEVICE_NEEDS_RESET`（0x40）；如果 DRIVER_OK 已经置上，还要发一次配置变更通知。
- ACRN 的 `virtio_config_changed()`（`devicemodel/include/virtio.h`）是在 isr 上置 config 位并发中断。

## 设计

- **模式**：复用 transport 现有的通知入口（Template Method：后端只说“出错了”，怎么通知由 transport 决定），不另造回调。
- **新增一个函数**：`devicemodel/core/virtio.c` 加 `virtio_needs_reset(struct virtio_base *base)`，形式与 `vq_interrupt` 并列。
    - `status |= VIRTIO_CONFIG_S_NEEDS_RESET`（`linux/virtio_config.h` 已有这个常量就直接用）；
    - `isr |= VIRTIO_ISR_CONFIG`（新增 0x2，与 `VIRTIO_ISR_QUEUE` 并列）；
    - 经 transport 的 notify 发一次中断。
- **中断怎么发**：
    - `transport->notify(base, vq)` 现在带一个 vq 参数。virtio-mmio 只有一根中断线；virtio-pci 是 INTx，或者 MSI-X 的 config 向量。
    - 实现者要读两个 transport 的 notify，确认传什么能让 config 中断发出去（例如传 NULL 表示配置变更）。
    - 所有 transport 都要覆盖。x86 的 virtio-pci 也要正确，即便那里目前不用 vhost。
    - irqfd 路径（arm64 上队列中断走 irqfd）：配置中断不经过 irqfd，经 DM 直接注入即可。核对这样做和 irqfd 不冲突。
- **调用点**：`net_status` 和 `vsock_status` 失败分支里，停掉 vhost 之后调用 `virtio_needs_reset`。
- **复位**：guest 写 status 0 时，`virtio_reset_dev` 把 status 和 isr 清零，`NEEDS_RESET` 随之清掉。核对确实如此。
- **guest 读 status**：virtio-mmio 的 `STATUS` 寄存器和 virtio-pci 的 `device_status` 读回来要带 0x40。
- **guest 写 status 不能把 0x40 抹掉**：
    - virtio 规范规定驱动不得写 `NEEDS_RESET`，但驱动通常会把读到的值或上新位再写回去。
    - 核对 `virtio_set_status` 的行为。0x40 只能由设备置、由复位清，guest 写回时要保留，或者至少不能因此出错。

## 不做

- 其他设备的出错路径，比如 virtio-blk 遇到 I/O 错误仍然只回 `IOERR`，不用 NEEDS_RESET。
- x86 的 vhost。
- guest 侧收到通知之后的恢复动作。Linux 6.12 的 virtio 核心不处理 NEEDS_RESET，只调用驱动的 `config_changed`。

## 验收

1. **host 测试**（RED 先写）：
    - `tests/host/virtio_vhost_test.c`：让 vhost 启动失败（用测试替身让 ioctl 出错），然后断言：
        - status 寄存器读回来带 0x40；
        - isr 带 0x2；
        - 恰好发了一次中断；
        - guest 写 status 0 之后，status 和 isr 都清零。
    - net 和 vsock 两条路径各覆盖一次。
    - `tests/host/virtio_test.c` 或 `virtio_mmio_test.c`、`virtio_pci_test.c`：两个 transport 上 config 中断都能发出，读回的 status 都带 0x40。
2. **全量门禁**：`gates.sh` 全部 rc=0。
    - 本片改了 DM，所以 arm64 的 `/hyper-dm` 和 x86 的 `bin/hyper-dm` 都要换进 gate 镜像并重新 pin。
    - 关卡②要加跑 `test-x86-dm`（svm 和 vmx 各一次）。
3. **gate 里实测**：在 Linux gate 里真正触发一次 vhost 启动失败，做不做由实现者评估。比如能否让 `VHOST_NET_SET_BACKEND` 用一个已经关掉的 tap 失败，再读 guest 的 `/sys/bus/virtio/devices/virtioN/status`。如果需要往 DM 里加只为测试服务的开关，就不做，只保留 host 测试。

## RED 之后补定（2026-12-14）

1. **notify 的 vq 参数**：`transport->notify(base, NULL)` 表示配置变更。两个 transport 今天都不看 vq；在 `virtio.h` 的 notify 声明处注明 NULL 的含义，免得以后的 transport 去解引用它。transport 本身不用改。
2. **virtio-pci 没有 MSI-X**，只有 INTx，所以 spec 里提到的“MSI-X config 向量”不适用。
3. **virtio-mmio 上走 irqfd 也可以**：配置中断经 irqfd 发出（边沿线）没有问题，不强制绕开 irqfd。
4. **驱动写 0x40 一律忽略**：virtio 2.1.2 规定驱动不得置这一位。设备保留自己已经置上的 0x40，丢弃驱动写进来的 0x40。
5. **只在 DRIVER_OK 已置时发中断**（2.1.2 的要求）：`virtio_needs_reset` 总是置 0x40，但只在 DRIVER_OK 置上时才发通知。这条分支要补一个 host 用例，放进 test 提交。
6. **置了 0x40 之后不再重试**：设备进入 NEEDS_RESET 之后，驱动写非 0 的 status 不再交给后端的 status 钩子，也就不会再次尝试启动 vhost，直到驱动写 0 复位。这条也要补一个 host 用例：失败一次之后再写 DRIVER_OK，vhost 的 ioctl 一次都不会再调。
