# QEMU 9.2 的 amd-iommu：默认不翻译，缺页不报事件

**背景**：HV-028/AMD 在 q35 + `-device amd-iommu` 上做自检。hypervisor 用 edu 设备向 VM1 的 GPA 发起 DMA，期望经 VM1 的域落到 VM1 的 RAM；
再向 VM1 窗口外的 GPA 发起 DMA，期望被挡住。

## 现象一：设备表写对了，DMA 仍然按物理地址直达

自检输出 `VM1 RAM NOT written; outside WRITTEN`：两次 DMA 都按 GPA 原样写进了主机内存。日志显示 IOMMU 已经启用，DTE 也已写好。

**原因**：`hw/i386/amd_iommu.c` 的 `amdvi_host_dma_iommu` 为每个设备建两个内存区，一个是翻译区（`amd_iommu`），一个是 `amdvi-iommu_nodma`
别名（直通）。`x86-iommu` 的属性 `pt` 默认为 `true`，此时只启用别名、关闭翻译区，而且之后没有任何代码再切换回来。所以无论 DTE 怎么写，DMA
都不经过翻译。

**处理**：测试用 `-device amd-iommu,pt=off`（`Makefile` 的 `X86_PT_DEVICES`）。

**教训**：IOMMU 的 gate 必须验证“DMA 确实被翻译了”，不能只看寄存器和日志。自检用的地址要让“翻译”和“不翻译”落在不同的内存上：本例中 GPA
0x11FF000 不经翻译时落在 VM0 的 RAM 上，经过翻译才落在 VM1 的 RAM 上。

## 现象二：被挡住的 DMA 不产生 IO_PAGE_FAULT

窗口外的 DMA 确实被挡住了（内存没被改），但事件日志的尾指针一直是 0。

**原因**：`amdvi_page_walk` 读到值为 0 的下一级表项时直接 `return`，不调用 `amdvi_page_fault`。只有“表项存在但缺少权限”才记事件。被挡住的
DTE（Mode 0、IR = IW = 0）走 `no_remap` 分支，同样不记事件。另外，QEMU 把读写方向编码在事件标志的 bit 1，规范规定在 bit 5（Linux 的
`EVENT_FLAG_RW`）。

**处理**：gate 用内存内容判断是否被挡住；事件解码由 host-test 覆盖。真机上的 `IO_PAGE_FAULT` 上报还没有验证过，记为已知缺口。
