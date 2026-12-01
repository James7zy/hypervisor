# HSM-007/ARM：io_req upcall 中断

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-229](https://linear.app/jamestam/issue/H-229)（父票 HSM-007 / H-148），批次 HSM-Core（至 2026-12-21）。
> 依赖已合入的 HV-025（io_req 页）、ADR-0033（virq 核心）、ADR-0034（中性 ABI）。

## 问题

hypervisor 把用户 VM 的 MMIO 请求发布到 io_req 页后，Service VM 的 HSM 靠 kthread + `msleep(1)` 轮询发现它：
毫秒级时延，空闲时也在转。ACRN 的做法是发布时向 Service VM 注入一个 upcall 中断。

## 设计（本片）

- **upcall 线属于 VM 配置**：`vm_config.upcall_irq`（0 = 无）。Service VM 配 `BOARD_HSM_UPCALL_IRQ` = 96
  （SPI 64；QEMU virt 上未接线，不与 UART 33、PCIe 35–38、GPIO 39、virtio-mmio 48–79 冲突）。号码由
  板级/arch 定，通用层只把它当 virq 号（ADR-0034）。
- **新来源 `VIRQ_SRC_HV`**：VM 初始化时 `virq_claim(service, upcall_irq, VIRQ_SRC_HV, 边沿)`，DM 和直通都
  不能驱动这条线。
- **发出**：通用函数 `vm_service_upcall()`（`common/vm/vm.c`）对 Service VM 的 upcall 线 `virq_pulse`。
  arm64 `mmio_forward` 在发布成功、vCPU 已转入 BLOCKED_IO 之后、`hv_restore` 之前调用它。顺序保证
  HSM 被唤醒时请求已在页上；若 HSM 抢在阻塞完成前处理完，`HC_IO_REQ_DONE` 返回 EBUSY，HSM 已有重试。
- **设备树**：`guest/qemu_virt.dts` 加 `hsm { compatible = "hyper,hsm"; interrupts = <0 64 1>; }`
  （边沿）。两个 VM 共用一份 DTS；VM1 里这条线没人驱动，无害。
- **HSM**：模块初始化时按 compatible 找节点、`irq_of_parse_and_map` + `request_irq("hsm-upcall")`；中断里
  置位并 `wake_up`。kthread 改为 `wait_event_interruptible(…, kick || kthread_should_stop())`，取消
  `msleep(1)`；DONE 遇 EBUSY 的短暂重试（`usleep_range`）保留——那是等目标 vCPU 完成阻塞，不是轮询请求。
  没有节点或申请失败时不退回轮询：打印一次警告，io_req 消费者的 START 返回 `-ENODEV`。
- 选用模式：沿用既有 vuart 的“配置给线号 + 启动时认领 + `virq_pulse`”，不新增抽象。

```mermaid
sequenceDiagram
    participant U as 用户 VM vCPU
    participant H as EL2（mmio_forward）
    participant P as io_req 页
    participant C as virq 核心
    participant S as Service VM HSM
    U->>H: 未映射 MMIO（Stage-2 abort）
    H->>P: io_req_publish → PENDING
    H->>H: vCPU → BLOCKED_IO
    H->>C: vm_service_upcall → virq_pulse(96, VIRQ_SRC_HV)
    C->>S: vGIC SPI 96
    S->>S: hsm-upcall 中断 → wake_up kthread
    S->>P: 取走请求，处理，COMPLETE
    S->>H: HC_IO_REQ_DONE → 唤醒用户 vCPU
```

## 不做

- 交给用户态 DM（ioctl 取请求/写完成）：HSM-007/通用（H-221）。
- upcall 合并/限速、每 vCPU 一条线：ACRN 也只用一个向量。
- x86 的 upcall 向量：AMD-DM / Intel-DM。
- **未使能的 upcall 线让 Service VM 的 WFI 无法阻塞**（关卡②评审 minor）：Service VM 没使能 96 时
  （裸金属 `mmio_fwd` 场景；Linux 在 `hsm.ko` 加载前或卸载后），脉冲留在 `spi_pend`，WFI 每次自唤醒、让出
  ——空转而不是挂死。这是 HV-018a 已有的“pending 未使能也算可投”缺口；代码处有 `ponytail:` 注释，
  触发条件：Service VM 在没有 HSM 的情况下长时间运行并转发 MMIO。
- 本片的 Linux gate 证明 upcall 投递了且消费者能被它唤醒；“不轮询”靠代码保证（等待条件只有 kick），
  gate 区分不了“既轮询又收中断”的实现。

## 验收

- Linux gate：VM1 两次 io_req 探测仍成功（`HSM: vm0 io_req handled 2`）；VM0 的 `/proc/interrupts` 里
  `hsm-upcall` 计数 ≥ 2；HSM 源码不再有请求轮询的 `msleep`。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿；io_req 往返时延不在本片测（随 H-221 的
  用户态交接一起报告）。
