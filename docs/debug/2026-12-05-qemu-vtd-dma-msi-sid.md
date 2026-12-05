# QEMU VT-d：DMA 伪造的 MSI 没有 requester ID，源校验被跳过

**背景**：vMSI 落地后（ADR-0044 的通用子票），guest 写 edu 的 MSI capability 只进 hypervisor 的影子，edu 的 MSI 一直关着。
`vmx-pt` 原来靠 guest 自己编程 edu 的 MSI（可重映射格式，handle 20 与 0x80）来证明 VT-d 的源校验（`reason 0x26`）和
“没有 IRTE”（`reason 0x22`），这条路没了。ADR 设想改用 edu 的 DMA 直接写中断地址区来伪造同样的两条消息。

## 发现一：DMA 写进中断区时 SID 是 0xffff，QEMU 不做源校验

在 QEMU 9.2（`hw/i386/intel_iommu.c`、`hw/misc/edu.c`、`include/hw/pci/pci_device.h`）里：

- edu 的 DMA 用 `pci_dma_write`，属性固定是 `MEMTXATTRS_UNSPECIFIED`；
- `vtd_mem_ir_write` 只在属性不是 unspecified 时取 `requester_id`，否则 SID 是 `X86_IOMMU_SID_INVALID`（0xffff）；
- `vtd_irte_get` 只在 `sid != X86_IOMMU_SID_INVALID` 时检查 IRTE 的 SVT / SID。

所以伪造的 handle 0x80 仍被挡住，但故障里写的是 `dev 0xffff`。伪造的 handle 20（edu 自己 I/O APIC 引脚的 IRTE，SVT = 01、
SID = I/O APIC）则**被送达**：主机向量 0x30 + 20 → 注入 VM1 的 pin 16，guest 多收到一次中断。设备自己发的 MSI
（`msi_send_message`）带 requester ID，不受影响。真机上设备对中断地址区的 DMA 写带着它自己的 requester ID，源校验照常；
这是 QEMU 模型的限制，不是 hypervisor 的洞。

## 发现二：启动自检里的中断故障为什么看不到

QEMU 的 VT-d 只有一个故障记录寄存器（FRCD）。hypervisor 用 100 Hz 定时器在 pCPU0 上轮询（`vtd.c` 的 `fault_drain`），但启动
自检时中断关着，定时器还没跑过：自检第 3 步（DMA 到 32 MB）的故障占住记录，后面的故障全部丢失（PFO）。这就是
[AMD-Vi 释放设备的笔记](2026-12-05-amdvi-detach-iv.md)里“VT-d 上没看到句柄 0x40 的 `interrupt blocked` 行”的原因：消息被挡住了，
记录丢了。故障路径本身没有错。

## 处理

- 源校验的覆盖改由 hypervisor 自己的启动自检提供（`tests/x86/pt_dma_test.h` 的 `pt_dma_msi_sid`，只在 VT-d 构建）：edu 交给 VM1
  的 guest 运行之前，hypervisor 直接写 edu 的 MSI capability，从 edu 自己的 requester ID（0x20）发 handle 20 与 handle 0x80，
  每发一条之前先“排空”：忙等两个轮询周期，再手动跑一次 `hv_timer_expire`（就是定时器中断会做的事）。最后把 MSI Enable 恢复成关。
- guest 的 `pt1.S` 只留 handle 0x80 的 DMA 伪造，expect 加 `dev 0xffff handle 0x80 reason 0x22`。

## 验证

- `make test-x86 X86=vmx`：10 PASS；`vmx-pt` 打印 `dev 0x20 handle 0x14 reason 0x26`、`dev 0x20 handle 0x80 reason 0x22`
  （自检）和 `dev 0xffff handle 0x80 reason 0x22`（guest 伪造），VM1 没有多余的中断。
- 变异：I/O APIC 的 IRTE 不置 SVT（`vtd_tbl.c` 的 `IRTE_SVT_SID`）→ `reason 0x26` 一行消失，`vmx-pt` 失败。

**未验证**：真机上 DMA 写中断区的行为（按 VT-d 规范它是带 requester ID 的中断请求）。
