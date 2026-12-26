# ARM：虚拟 ITS / LPI 表的缓存属性

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

GITS_CBASER、GITS_BASER\<n\>、GICR_PROPBASER、GICR_PENDBASER 的 InnerCache / OuterCache / Shareability 字段规定 ITS 与 Redistributor
用什么属性访问这些表。EL2 原样保存并读回 Guest 写入的值，读表时却始终用 Normal-WB、Inner Shareable。Guest 若写入 Non-cacheable 或 Device、
读回一致，就可以合法地用不经缓存的方式写命令队列和表；没有 FEAT_S2FWB 的硬件（RK3588）上，EL2 可能读到缓存里的旧内容。
Linux 默认写 RaWaWb，不受影响。来源：EL2 取指读到旧指令那一片的盘点。

## 决定

让寄存器反映 EL2 的实际行为：写入时规整这些字段，读表路径不改。四个寄存器同一规则，复位值也一样：

- Shareability：总是读回 Inner Shareable（1）。
- OuterCache：总是读回 0（与 Inner 相同）。
- InnerCache：0（Device）、1（Non-cacheable）读回 7（RaWaWb，EL2 实际使用的属性）；2..7 原样读回。

依据：Arm 寄存器说明允许 OuterCache 和 Shareability 是固定值（由实现定义，已不推荐）。**InnerCache 没有这句话，改写它偏离架构原文**；
KVM 和 Xen 都这样做（KVM 改成 RaWb），Linux 在它们之上正常运行。与 KVM 不同的是，这里不保留 Non-shareable：EL2 不会那样访问。
限制：vITS 不能让 Linux 走 non-shareable 路径（DT 的 `dma-noncoherent`，或 RK3588 勘误所认的 IIDR `0x0201743b`），否则它初始化 BASER 会失败；
现在两者都不出现。

不做：按字段决定是否清缓存（每次读表多一次维护操作）；io_req 页的属性（另记为缺口）。

## 验证

host 测试覆盖每个寄存器、32 位与 64 位写；QEMU 门禁；RK3588 跑 Linux 回归（两个直通设备的 LPI 不变）。

## 实现

`vgic_its.h` 新增一个内联函数 `vits_table_attrs(v, inner, outer)`，在三个地方调用：

- 写入路径：64 位写和 32 位半字写都会经过它。GITS_CBASER、GITS_BASER0/1 在 `vits_mmio` 里处理，GICR_PROPBASER 和 GICR_PENDBASER 在 `vgicr_write_rd` 里处理。
- 复位值：`vits_vm_init` 和 `regs_reset`。
- 读表路径：没有改。`its_mem` 仍然经 `cpu_arch_map_ram` 窗口（MAIR 0xFF）做 8 字节读写，不做缓存维护。

字段位置：

| 字段 | GITS_CBASER / GITS_BASER\<n\> | GICR_PROPBASER / GICR_PENDBASER |
|---|---|---|
| InnerCache | [61:59] | [9:7] |
| OuterCache | [55:53] | [58:56] |
| Shareability | [11:10] | [11:10] |

常量 `VITS_GITS_INNER/OUTER`、`VITS_GICR_INNER/OUTER` 给出这两组字段的位置。

GICR_PENDBASER 也按同一规则处理，虽然 EL2 并不读 pending 表（pending 状态保存在 EL2 内部的 `lpi_pend` 里）。这样做是为了让四个寄存器一致，也让 guest 读回的值不承诺 EL2 并没有采用的属性。

在 `its_read` 报告 GITS_IIDR 的地方，加了一条注释：它不能改成 RK3588 的值 `0x0201743b`，原因见下文“限制”。

设计模式：这里没有引入新结构，只是把规整逻辑放进一个辅助函数，在两个寄存器模块的写入点和复位点复用。GoF 的模式都不适用。

## 依据与偏离

**Arm 的寄存器说明**来自 A-profile SysReg XML 2026-03 的**镜像页**（kib.kiev.ua）。本地没有 IHI0069 的 PDF，下文引的是镜像页上的原句；PROPBASER 一条是转述。

- 四个寄存器的 OuterCache 和 Shareability："It is IMPLEMENTATION DEFINED whether this field has a fixed value or can be programmed by software." / "Implementing this field with a fixed value is deprecated." 所以把这两个字段固定是架构允许的，只是已不推荐。
- 四个寄存器的 InnerCache 只有编码表和 "On a GIC reset, this field resets to an architecturally UNKNOWN value."，**没有**允许固定值的句子。所以 InnerCache 按原文是普通的可写字段。
- 所有属性字段的复位值都是 UNKNOWN，复位后读回规整后的值是允许的。

**InnerCache 的偏离：** 把 0（Device-nGnRnE）和 1（Non-cacheable）读回成 7，偏离了架构原文。这是有先例的偏离，不是架构允许的做法：

- KVM（`arch/arm64/kvm/vgic/vgic-mmio-v3.c`、`vgic-its.c`）：
  - InnerCache：只把 nCnB 和 nC 改成 RaWb（3）；
  - Shareability：只把 Outer Shareable 改成 Inner，Non-shareable 保留；
  - OuterCache：SameAsInner 和 nC 保留，其余改成 SameAsInner。
- Xen（`xen/arch/arm/vgic-v3.c`、`vgic-v3-its.c`）：与 KVM 相同，只是 Outer 的其余值改成 nC。
- Linux 在这两者之上都运行正常。

与它们的差别有两处：

- InnerCache 规整成 7 而不是 3，照“读回 EL2 实际使用的属性”的原则。
- Shareability 和 OuterCache 一律固定，不保留 Non-shareable 和 Outer nC，因为 EL2 不会那样访问。

以前说“KVM 的 `vgic_sanitise_*` 是同样的做法”不准确，以这里为准。

**guest 怎样处理读回的值**（Linux 6.12.103 的 `drivers/irqchip/irq-gic-v3-its.c`，U-Boot 取自 `qemu-11.1.4/roms/u-boot/arch/arm/lib/gic-v3-its.c`）：

- **Linux `its_setup_baser`**：
  - Shareability 读回不同时，改用读回的值；读回为 0 时，再把 cache 改成 nC，然后重试。
  - 之后只要读回与写入不一致（包括 InnerCache），就报 "doesn't stick" 并返回 -ENXIO，ITS 不可用。
  - 它默认写 RaWaWb、Inner Shareable、Outer 0，在本模型下读回完全一致。
- **Linux 的 CBASER、PROPBASER、PENDBASER**：只看 Shareability，读回 NS 时改写 nC 并自己 clean 到 PoC；不看 InnerCache。本模型的 Shareability 固定为 IS，这条回退路径不会被触发。
- **Linux 写表的方式**：总是经内核线性映射（Normal WB）写这些表，所以不论属性怎么读回，EL2 都能读到它写的数据。问题只出在 stage-1 用 NC 或 Device 映射这些表的 guest 身上。
- **U-Boot**：只写 PROPBASER 和 PENDBASER（RaWaWb | IS），读回用 32 位 `readl`，这里支持半字读；不碰 GITS_CBASER/BASER。
- **Zephyr**：本地没有源码，没有查。

## 限制

Linux 有一条强制 non-shareable 的路径（`ITS_FLAGS_FORCE_NON_SHAREABLE`），触发条件有两个：
- DT 的 ITS 节点带 `dma-noncoherent`；
- IIDR 为 `0x0201743b`，并且机器是 rk3588。

走这条路径时，`its_setup_baser` 写 nC，读回不一致，报 "doesn't stick"，ITS 探测失败。在 KVM 和 Xen 下也是如此。

我们现在两个条件都不满足：vITS 的 IIDR 是 0x43B；`guest/arm64/rk3588.dts` 和 DM 的 `fdt.c` 生成的 vITS 节点都没有 `dma-noncoherent`。

约束：以后不能给 vITS 节点加 `dma-noncoherent`，也不能把 IIDR 改成 RK3588 的值。代码里已有注释（IIDR 处，以及 DM 的 `fdt.c` 和两个 guest dts 的 ITS 节点）。

## 测试与结果

- **`tests/host/vits_test.c` 的 `test_attrs()`**：
  - 复位值：CBASER、BASER0/1 读回规整后的值，BASER2 读 0，`vits_propbaser` 读回 Inner 7 | IS。
  - CBASER、BASER0、BASER1 各自遍历 Inner × Outer × SH 的 256 种组合，各用三种写法：一次 64 位写；两次 32 位写；先 64 位写，再只改高半。
  - Valid、地址、Size、Page_Size 不受影响；Type/Entry_Size 仍然只读，Indirect 仍然 RAZ。
  - Linux 写的值原样读回。
  - 原有的精确比较改成屏蔽属性字段后再比较。
- **`tests/host/vgic_mmio_test.c` 的 `test_lpi_table_attrs()`**：
  - 经 GICR 帧 1，检查 PENDBASER 的复位值。
  - PROPBASER 和 PENDBASER 各遍历 256 种组合 × 三种写法；PTZ 仍然只写，读回 0。
  - Linux 和 U-Boot 写的值原样读回，`vits_set_propbaser` 收到的也是规整后的值。
- **RED**（只有测试，没有修复）：vits 有 6 条新断言失败，256 种组合里 250 种不符；vgic_mmio 有 3 条新断言失败。
- **修复之后**：`make host-test` 通过，vits 19066 条断言，vgic_mmio 405210 条断言。另外，`check-arch-boundary`、`check-offsets`、`check-offsets-target`，qemu_virt 与 rk3588（svm、linux_smmu）的构建，以及 x86 svm/vmx 的构建也都通过。
- **不加裸机场景**：读回的语义完全在这两个寄存器模拟文件里，host 测试编译的就是同一份源码；陷入的路由已经由 `vgicfuzz`、mmio 等场景覆盖。端到端的验证是 RK3588 上的 Linux 回归。

### 门禁与上板

- QEMU（D，35a1476e + 28627bf9）：`make test`（60 行 `ALL PASS`）、`make test-linux` ×2、30 分钟 soak、`dm_tee` 全部通过。各 VM 的 ITS 启动行与修改前一致
  （Inner Shareable，没有 "doesn't stick" 或清缓存回退），直通设备的 MSI / MSI-X 计数正常。DM 与各 dtb 二进制不变。
- RK3588（1 次上电）：Linux 回归通过（`HV_SEA=1`）。板上只有 VM1 有 vITS，它的 ITS 启动行与修改前一致，直通网卡的 LPI 计数在链路本地 ping 后增加。
- 没有真实 Guest 写过 Non-cacheable 或 Device 的值，改写这一步只有 host 测试覆盖。
- 评审：PASS。

## 已知缺口

1. EnableLPIs = 1 时，GICR_PROPBASER 和 GICR_PENDBASER 仍然接受写入。架构上，PENDBASER 此时的写入是 UNPREDICTABLE，PROPBASER 允许实现成只读，所以我们的行为在允许范围内，但 KVM 会忽略这时的写入。
2. PROPBASER 和 PENDBASER 的 RES0 位（例如 PROPBASER 的 [63:59]、[55:52]）原样保存，KVM 会清掉。
3. 实际上全 VM 只有一份 PROPBASER，而 GICR_TYPER 报的是 CommonLPIAff = 0。
4. 不按属性做缓存维护（见“决定”的“不做”）。io_req 页的属性仍然是另一个缺口。
