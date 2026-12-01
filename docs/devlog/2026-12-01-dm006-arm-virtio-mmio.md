# DM-006/ARM：virtio-mmio v2 传输层

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-dm006-arm-virtio-mmio.md)，设计见
> [spec](../superpowers/specs/2026-12-01-dm006-arm-virtio-mmio-design.md)。

## 做了什么

- `devicemodel/hw/virtio_mmio.c`：virtio-mmio v2 寄存器组，作为 DM-006/通用 的 `virtio_transport`
  挂在 DM-010 的区间表上；完成时经 `vm_set_gsi_irq` 给 VM1 的线发脉冲。
- `--test-dev` 多了一个 virtio 测试设备：设备号 `0xffff`（没有驱动认领）、VM1 IPA `0x0b000000`、线 97。
- guest：内核开 `CONFIG_VIRTIO=m`、`CONFIG_VIRTIO_MMIO=m`；只有 VM1 的设备树带 `virtio,mmio` 节点
  （DTS 里 `#if HV_VM == 1`）。

## 怎么用

```sh
# VM0
/hyper-dm --vmid 1 --test-dev &
# VM1（DM 附着之后再加载驱动）
insmod /virtio.ko; insmod /virtio_ring.ko; insmod /virtio_mmio.ko
cat /sys/bus/virtio/devices/virtio0/device    # 0xffff
cat /sys/bus/virtio/devices/virtio0/status    # 0x00000001（ACKNOWLEDGE）
```

```mermaid
stateDiagram-v2
    [*] --> 复位: Status=0（后端 reset → virtio_reset_dev；传输层恢复 qsize/选择字）
    复位 --> 已确认: ACKNOWLEDGE
    已确认 --> 有驱动: DRIVER
    有驱动 --> 协商完成: FEATURES_OK（子集且含 VERSION_1，否则不置位）
    协商完成 --> 运行: DRIVER_OK（此后 QueueNotify 才转给后端）
    运行 --> 复位: Status=0
```

## 怎么排查

- VM1 加载 `virtio_mmio.ko` 后卡住：DM 没附着（转发的 MMIO 在等 Service VM）。先在 VM0 起 `hyper-dm`。
- `/sys/bus/virtio/devices/` 为空：VM1 的 DTB 没有节点（确认用的是 `guest-vm1.dtb`），或模块没加载。
- 配置空间读出 0：访问宽度不是 1/2/4，或越过后端的 `cfgsize`——传输层直接丢弃，后端看不到。

## 为什么这样做

- 驱动做成模块：设备节点在启动时就被探测，那时 DM 还没起来；6.12 的 `virtio_mmio.device=` 参数在
  sysfs 里只读，不能运行时添加。
- 只给 VM1 节点：Service VM 自己的转发访问会失败关闭（`mmio_forward` 拒绝 Service VM）。
- 配置空间由传输层校验（评审 M1）：ACRN 的后端（如 `virtio_console_cfgread`）直接按 `offset`/`size`
  拷贝，校验在 ACRN 的传输层里；vendor 过来时契约必须一致。
