# QEMU 9.2 的 AMD-Vi 中断重映射：缓存、目标中止与 DMA 伪造

**背景**：ADR-0044 的 /AMD 子票要求第一小时确认两件事：QEMU 的 `amd-iommu` 会不会缓存 IRTE（决定失效命令能不能在 gate 上验证）、
目标中止（target abort）会不会记事件日志（决定反例能看到什么）。读的是 `qemu-9.2.4/hw/i386/amd_iommu.c`（gate 用的修补版 QEMU
只改了 SVM 的中断注入，没有动这个文件）。

## 发现一：IRTE 与 DTE 都不缓存，`INVALIDATE_INTERRUPT_TABLE` 是空操作

- `amdvi_int_remap_msi` 对每条消息先 `amdvi_get_dte` 从内存读 DTE，再 `amdvi_get_irte` 用 `dma_memory_read` 读 IRTE，没有任何缓存。
- `amdvi_inval_inttable` 只检查保留位，然后 `x86_iommu_iec_notify_all`——那是给 KVM 内核 irqchip 的 MSI 路由用的通知，TCG 下没有监听者。

所以 gate 验证不到“写 IRTE 后漏发失效”：少发 `INVALIDATE_INTERRUPT_TABLE` 的变异在 QEMU 上会照样通过（读代码推断，未实跑）。命令格式本身会被检查
（`cmd[0]` 的 16–59 位或 `cmd[1]` 非零就记 ILLEGAL_COMMAND 事件），本片的命令只放 DeviceID，事件日志里没有出现过它。

## 发现二：目标中止不进事件日志，只有一次 stderr

- `IntCtl` = 00b、`RemapEn` = 0、`IntCtl` 保留值都返回错误；`amdvi_mem_ir_write` 对错误只 `error_report_once("failed to remap
  interrupt from devid 0x%x")` 然后丢掉消息（代码里是 `TODO: log the event`）。`error_report_once` 每个调用点整个进程只打一次。
- 因此 gate 判断“被挡住”只能看结果：消息没有送达（LAPIC 的 IRR、guest 的计数）。QEMU 的那一行 stderr 进 `run_x86_test.sh` 的输出，
  但它只说明“第一次”被挡，分不出后面哪一条，不作为 expect。

## 发现三：QEMU 不检查 `IntTabLen`

`amdvi_get_irte` 用 `data & 0x7FF` 作下标直接加到表基址上，不和 DTE 的 `IntTabLen` 比。真硬件对越过表长的下标做目标中止。
如果按 ADR-0044 的表格把每设备 IRT 定为 32 项（`IntTabLen` = 5），设备发 `data` = 0x7FF 的消息时 QEMU 会读到表后 8 KB 以内的任意内存，
可能是另一个设备的 IRT，甚至别的数据。

**处理**：IRT 定为 2048 项（`IntTabLen` = 1011b，8 KB，`AMDVI_IRT_N`），覆盖 `data[10:0]` 能表达的全部下标。没填的项是 0
（`RemapEn` = 0，目标中止），所以不论 IOMMU 查不查表长，设备都只能用到自己表里 hypervisor 填过的项。代价是每个接上的设备 8 KB
（`IOMMU_DEV_MAX` = 8，共 64 KB 静态内存）。Linux 用 512 项（`DTE_INTTABLEN_512`），同样不防这个模型缺口。

## 发现四：edu 的 DMA 伪造不了“来自 edu 的”中断写

- edu 的 DMA 走 `pci_dma_rw(..., MEMTXATTRS_UNSPECIFIED)`，不带请求方 ID。设备地址空间里 0xFEE00000 起的 `amdvi-iommu_ir` 子区
  在 `attrs.unspecified` 时把 sid 当作 `AMDVI_IOAPIC_SB_DEVID`（00:14.0 = 0xa0，I/O APIC 的南桥 ID）。
- 0xa0 的 DTE 是启动时的默认表项（`IV` = 0），因为 hypervisor 的 I/O APIC 中断不经重映射（`x86_iommu_rte` 原样返回 RTE），
  也必须走这一项。所以 QEMU 上 guest 让 edu DMA 写 0xFEExxxxx 会被当成 I/O APIC 的兼容格式中断**放行**。

这与 VT-d 上的情况（[调试笔记](2026-12-05-qemu-vtd-dma-msi-sid.md)：sid 0xffff，跳过 IRTE 的源校验）是同一个模型限制。真机上设备的
DMA 写带自己的请求方 ID，查的是自己的 DTE 和 IRT。处理沿用关卡②对 VT-d 的方案 2：伪造由 hypervisor 的启动自检从 edu 自己的请求方 ID
发出（`pt_dma_test.h` 的 `pt_dma_msi_irt`：edu 已接上、表里还什么都没填时写 edu 的 MSI capability，`data` = 0xF0，看本 pCPU 的 LAPIC
IRR）；guest 的 `pt1` 只做正例，不做 DMA 伪造。

## 发现五：`IntCtl` = 01b（pass）在 QEMU 上送出的是向量 0

`__amdvi_int_remap_msi` 的 pass 分支把原消息拷进 `translated` 后返回 0，调用方 `amdvi_int_remap_msi` 却对所有返回 0 的
fixed / arbitrated 消息再调一次 `x86_iommu_irq_to_msi_message(&irq, translated)`，用还是全 0 的 `irq` 把拷好的消息覆盖成
“APIC 0、向量 0”。向量 0 是非法向量，LAPIC 不收。所以 QEMU 上 01b 看起来和“挡住”一样：启动自检的反例分不出 01b，
只有正例（`pt1` 收不到 0x51 / 0x52）会失败。真机上 01b 会原样放行，这一项要靠 host 测试（`amdvi_dte_irt` 对 01b 返回 NULL、
`test_dte` 的整字比对）和正例一起守。`IV` = 0 不经这条路（直接 `memcpy` 后 `goto out`），在 QEMU 上真的放行。

## 变异核对（pt 场景，SVM，2026-12-05）

| 变异 | 自检反例 | `pt1` 正例 | pt 场景 |
|---|---|---|---|
| DTE 不置 `IV` | `DELIVERED` | `x1` 带 0x8000 | FAIL |
| DTE 的 `IntCtl` 写成 01b | `blocked`（发现五） | `x1` 带 0x8000 | FAIL |
| DTE 的 `IntCtl` 写成 00b | `blocked` | `x1` 带 0x8000 | FAIL |
| `x86_irq` 不把 0x48–0x87 交给 `ptdev_msi_irq` | `blocked` | `x1` 带 0x8000 | FAIL |

少发 `INVALIDATE_INTERRUPT_TABLE` 的变异没有跑：按发现一它在 QEMU 上必然通过。

## 未验证

- 真机上 `INVALIDATE_INTERRUPT_TABLE` 的时序（QEMU 不缓存）。
- 真机上越过 `IntTabLen` 的目标中止和 IO_PAGE_FAULT 之外的中断事件（QEMU 两者都不做）。
