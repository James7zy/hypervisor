# AMD-Vi 释放设备时的 DTE：IV 位与 QEMU 能看到什么

**背景**：ADR-0044 关卡②的条件①：设备从 VM 释放（deassign、VM destroy）时，`iommu_arch_detach` 用 `amdvi_dte_blocked()`
（`IV` = 0，中断原样放行）。如果真是这样，被释放设备的 MSI 不经重映射、以兼容格式送到任意 pCPU，只剩 quiesce 清掉的
Bus Master 在挡。ADR-0043 承诺分给 VM 的设备不能发 MSI；VT-d 没有这个洞（IR 开启，没有 IRTE 即被挡）。

## 发现一：旧代码实际上没有漏，只是碰巧

`amdvi_dte_blocked()` 返回的四个 qword 里 `IV` = 0，但旧的 `iommu_arch_detach` 只写回 qword 0 和 1。qword 2 保留着
`amdvi_dte_attach()` 写的 `IV` = 1、`IntCtl` = 00b，所以释放后 MSI 仍被挡。注释、`amdvi_tbl.h` 的说明和 ADR-0043 的表格都说
释放后是 `IV` = 0，与表里的实际内容不符。

这个“碰巧”撑不到 ADR-0044 的 /AMD 子票：那时 attach 的 qword 2 是 `IntCtl` = 10b 加本设备 IRT 的根指针，detach 不写 qword 2
就会留下一个指向已释放 IRT 的表项。

**处理**：新增 `amdvi_dte_released()`（挡 DMA，同 `amdvi_dte_blocked`；另置 `IV` = 1、`IntCtl` = 00b），detach 写全四个 qword：
先 qword 0（权限先关），再 1、2、3，最后照旧 `INVALIDATE_DEVTAB_ENTRY` + `INVALIDATE_IOMMU_PAGES` + `COMPLETION_WAIT`。
启动时的默认表项不变（`IV` = 0）：I/O APIC、IOMMU 自己、从没分给 VM 的设备（包括 Service VM 用的设备）中断照常送达。

## 发现二：QEMU 9.2 能看到 IV 的差别（`pt=off` 时）

ADR-0043 写的是“QEMU 只有在 `intremap=on` 时才会检查 IV，所以 gate 验证不到这一条”。读 `hw/i386/amd_iommu.c` 的结果不同：

- `amdvi_host_dma_iommu` 给每个设备的翻译区叠了一个 `amdvi-iommu_ir` 子区（0xFEE00000 起，优先级 1）。`pt=off` 时翻译区启用，
  设备发出的 MSI（`msi_send_message` 走设备的 bus master 地址空间）都进 `amdvi_mem_ir_write`。
- `amdvi_int_remap_msi` 每次直接从内存读 DTE（不缓存）。`IV` = 0：原样送出。`IV` = 1 且没有 `intremap=on`：返回错误，消息被丢弃，
  QEMU 在 stderr 打一次 `failed to remap interrupt from devid 0x..`。`IV` = 1 且 `intremap=on`：按 `IntCtl`，00b 即 target abort。
- `pt=on`（QEMU 的默认）时翻译区连同这个子区一起关闭，MSI 直达 APIC，IV 不起作用。

所以 pt 场景（`amd-iommu,pt=off`）能区分：被释放的 edu 按 guest 可能留下的方式编程 MSI（向量 `X86_VEC_KICK`、目标 APIC ID 0），
hypervisor 关着中断读 LAPIC 的 IRR，送达则该位被置上。

## 验证

- host-test：`amdvi_dte_released()` 覆盖在已接上的表项上，qword 0 = V | TV，qword 1、3 = 0，qword 2 = `IV`。
- pt 场景：`[hv] pt-dma: released ok, its write blocked, its MSI blocked; assigned again ok`。
- 变异：detach 写回 `IV` = 0 → host 测试 `d[2] == 1U` 失败；pt 场景输出 `its MSI DELIVERED`，`pt.txt` 失败。
- 旧代码（detach 不写 qword 2）跑新检查：MSI 被挡，印证发现一。

- VT-d（`make test-x86 X86=vmx` 的 vmx-pt）：同一检查用可重映射格式、句柄 0x40（没有 IRTE），因为 QEMU 的 VT-d 把兼容格式一律放行
  （不实现 CFI）。消息没有送达，但也没有出现句柄 0x40 的 `VT-d: interrupt blocked` 行，被挡的具体环节没有查清。

**未验证**：真机上 `INVALIDATE_DEVTAB_ENTRY` 之后 IV 是否及时生效（QEMU 每次都直接读 DTE，不缓存中断部分）；
VT-d 上这条消息在哪一环被挡（见上）。
