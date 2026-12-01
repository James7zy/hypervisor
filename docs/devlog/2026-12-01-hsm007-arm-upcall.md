# HSM-007/ARM：io_req upcall 中断

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-hsm007-arm-upcall.md)。

## 做了什么

- Service VM 的配置带一条 upcall 线（`BOARD_HSM_UPCALL_IRQ` = 96，QEMU virt 上没有设备驱动这条 SPI），
  hypervisor 启动时以 `VIRQ_SRC_HV` 认领。
- 用户 VM 的 MMIO 请求发布到 io_req 页、vCPU 阻塞后，hypervisor 脉冲这条线。
- 设备树 `hsm { compatible = "hyper,hsm"; interrupts = <0 64 1>; }`；HSM `request_irq("hsm-upcall")`，
  消费者线程睡在等待队列上，不再每毫秒轮询。

## 怎么排查

- `grep hsm-upcall /proc/interrupts`（Service VM）：计数不涨说明 upcall 没送达——查 Service VM 是否使能了 96
  （HSM 是否加载）、EL2 侧 `mmio_forward` 是否走到了发布之后。
- 计数在涨但请求挂着：看 HSM 消费者是否在“处理完请求、DONE 还没发出”时睡着了（已修：有进展就再扫），
  以及 DONE 是否一直 EBUSY（目标 vCPU 还没完成阻塞）。
- HSM 加载时打印 “no hyper,hsm upcall line”：用的是没有 `hsm` 节点的旧 DTB；此时 io_req 消费者拒绝启动。

## 为什么这样做

- 一条线、一个来源，与 ACRN 的 upcall 向量一致；按“配置给线号 + 启动认领 + `virq_pulse`”复用 vuart 的路子。
- 先阻塞再脉冲：HSM 被唤醒时请求一定在页上；它若抢先完成，DONE 得到 EBUSY 会重试。
- 不留轮询退路：退路会掩盖中断路径坏掉的情况（第一次实现的丢 DONE 就是被轮询掩盖的）。
- `smp_store_mb` 清 kick：清除必须先于读槽可见，否则与 ISR 交错会丢唤醒。
