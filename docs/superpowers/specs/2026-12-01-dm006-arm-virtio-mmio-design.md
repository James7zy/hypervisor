# DM-006/ARM：virtio-mmio v2 传输层

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-237](https://linear.app/jamestam/issue/H-237)（父票 DM-006 / H-153），批次 DM-Core（静态部分）。
> 依赖 DM-006/通用（H-230，已合入）。[ADR-0011](../../adr/0011-virtio-mmio-v2-modern-only.md)：modern-only。

## 问题

virtio 核心（DM-006/通用）没有传输层：guest 看不到任何 virtio 设备。ARM guest 用 virtio-mmio v2 的寄存器组
发现设备、协商 feature、配队列、发通知、收中断。另外，guest 内核目前根本没开 virtio（`CONFIG_VIRTIO_MENU`
关闭），这是本片验收的前提。

## 设计（本片）

- **传输层**：`devicemodel/hw/virtio_mmio.c`、`devicemodel/include/virtio_mmio.h`。
  - `struct virtio_mmio_dev`：所属 `virtio_base`、`device_id`、`ipa`、`irq`（VM1 的 virq 线号）、
    feature 选择字、`queue_sel`、驱动写的 64 位 feature、每队列最大长度 `qmax[]`（关卡② m5：取自后端
    在 linkup 前写进 `vq->qsize` 的值，与 ACRN 后端的写法一致）。
  - `virtio_mmio_init(t, base, device_id, ipa, irq)`：把自己挂成 `base->transport`，用 DM-010 的
    `register_mem()` 注册 0x200 字节的寄存器窗口。
  - 寄存器（virtio 1.x §4.2.2）：Magic / Version=2 / DeviceID / VendorID / DeviceFeatures(+Sel) /
    DriverFeatures(+Sel) / QueueSel / QueueNumMax / QueueNum / QueueReady / QueueNotify / InterruptStatus /
    InterruptACK / Status / QueueDesc / QueueDriver / QueueDevice（各 Low/High）/ ConfigGeneration（恒 0）/
    SHMLen（恒 -1：没有共享内存区）；`0x100` 起是设备配置空间：宽度必须是 1/2/4 且落在后端 `cfgsize`
    之内才转给后端的 `cfgread/cfgwrite`（照 ACRN：校验在传输层，后端直接拷贝；关卡② M1），`cfgsize`
    超过窗口的后端在初始化时被拒。寄存器只接受 4 字节对齐访问，其余读 0、写忽略。
  - 契约（关卡② m7 移交项）：QueueNum 必须是 2 的幂且不超过 `qmax`，否则忽略；队列已就绪时改地址被忽略；
    QueueNotify 只在 `DRIVER_OK` 之后、且队列已启用时转给后端；Status 写 0 时由核心复位后端，传输层再把
    选择字、驱动 feature、各队列长度恢复到初值。
  - 中断：`virtio_base` 加一个 `transport_dev` 指针（ACRN 的 `base->dev` 的位置），传输层的 `notify`
    经 vmmapi 新增的 `vm_set_gsi_irq(ctx, gsi, op)`（ACRN 同名，落到 HSM 的 `SET_IRQLINE`）给 VM1 的线发
    脉冲；InterruptStatus 读 `base->isr`，InterruptACK 清位。
- **测试设备**：`--test-dev` 再注册一个只有一个队列、设备号 `0xffff`（没有任何驱动认领）的 virtio 设备，
  位于 VM1 的 IPA `0x0b000000`（QEMU virt 上空闲、VM1 的 Stage-2 没有映射，所以会转发给 DM），中断线
  97（SPI 65）。
- **guest 侧**：
  - 内核：`CONFIG_VIRTIO_MENU=y`、`CONFIG_VIRTIO_MMIO=m`（`virtio.ko`、`virtio_ring.ko`、`virtio_mmio.ko`
    进 initramfs）。做成模块的原因：设备节点在启动时就被探测，那时 DM 还没附着，VM1 会卡在第一次 MMIO
    上；模块让 gate 在 DM 附着之后再加载驱动。`virtio_mmio.device=` 内核参数在 6.12 里是只读的，不能运行时
    添加，所以走设备树节点。
  - 设备树：只有 VM1 的 DTB 有 `virtio,mmio` 节点（`build_guest_dtb` 多传一个 `HV_VM`，DTS 用 `#if`）；
    VM0 是 Service VM，它的转发访问会失败关闭，不能有这个节点。
  - `guest/linux-6.12-qemu_virt.config` 与 `tests/linux-gate.sha256` 第 1 行（Image）、第 2 行（initramfs）
    一起更新。
- **Linux gate**：VM0 起 `hyper-dm --vmid 1 --test-dev`；VM1 依次 `insmod virtio.ko virtio_ring.ko
  virtio_mmio.ko`，然后读 `/sys/bus/virtio/devices/virtio0/{device,vendor,status}`，期望 `0xffff`、DM 的厂商号、
  `0x00000001`（ACKNOWLEDGE：Linux 写过复位与 ACK 并读回）；停止 DM，未命中为 0、DM 与 HSM 计数都恰为 8
  （Linux 6.12 的探测固定是 4 次标识读、复位写、ACK 读写、sysfs 读一次状态）。
- 选用模式：传输层实现 DM-006/通用 的 `virtio_transport`（Bridge 的另一半），寄存器窗口走 DM-010 的
  区间表（ACRN 的 mem_range 回调）。不另造总线。

```mermaid
sequenceDiagram
    participant G as VM1 Linux（virtio_mmio.ko）
    participant H as hypervisor
    participant D as hyper-dm（VM0）
    participant T as virtio_mmio 传输层
    participant C as virtio 核心
    G->>H: 读 0x0b000000（Magic）
    H->>D: io_req（转发）
    D->>T: emulate_mem → 寄存器 handler
    T-->>G: 0x74726976
    G->>T: Version / DeviceID / VendorID
    G->>T: Status=0（复位）
    T->>C: virtio_set_status(0) → 后端 reset → virtio_reset_dev
    G->>T: Status=ACKNOWLEDGE
    Note over G: 没有驱动认领 0xffff：停在 ACK
```

## 不做

- virtio-console 后端与 VM1 的 hvc0（DM-007）；真正的 guest 内存映射（H-246）。
- legacy（Version 1）、共享内存区、`VIRTIO_F_ACCESS_PLATFORM` 之类可选特性。
- 启动即可用的设备（DM 先于 VM1 启动）：静态 VM 的启动顺序问题留给 DM-007 一并定。
- **已知限制**：DM 没附着时 VM1 加载 `virtio_mmio.ko` 会让那个 vCPU 一直阻塞（转发的 MMIO 要等 Service VM）；
  gate 总是先起 DM。
- Linux gate 不走中断：没有驱动认领设备，就没有通知与中断；中断脉冲只在 host 测试里覆盖，DM-007 的
  console 第一次真正用到。

## 验收

- host `virtio_mmio_test`：标识寄存器；feature 两个窗口与协商；QueueNumMax / QueueNum 校验；队列地址与
  就绪；通知在 DRIVER_OK 前被忽略、之后转给后端；后端完成后中断线收到脉冲、InterruptStatus 置位、ACK 清位；
  Status 写 0 复位且恢复队列长度；非对齐 / 非 4 字节访问；配置空间转发。
- Linux gate：VM1 看到 `virtio0`，设备号 `0xffff`、状态 `0x00000001`。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿。
