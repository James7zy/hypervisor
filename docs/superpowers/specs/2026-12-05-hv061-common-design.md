# MSI 直通/通用：vMSI 配置空间模拟与 MSI 绑定表

**状态**：实现完成，`vmx-pt` 按架构师的方案 2 收尾（D10）。结果见文末。
**时间盒**：8 小时（2026-12-05 05:40 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**设计依据**：[ADR-0044](../../adr/0044-msi-passthrough.md)（Accepted）第一、二节与子票 1；本文只记落地时的取舍。
**架构覆盖**：通用（`common/pci/pci.c`、`pci_vdev.c`，`common/irq/ptdev.c`，`common/mm/iommu.c`，`include/pci.h`、`ptdev.h`、`vm.h`、
`iommu.h`）+ ARM（`guest/pt_pci.c` 改用通用辅助函数，`guest/vm.c` 三个拒绝的桩）+ x86（`common/vm_x86.c` 同上，SVM 与 VMX 共用）。
测试：host 测试四个文件，`tests/x86/guest/pt1.S` 的 VT-d 反例。
**ABI**：不变。没有新 hypercall，DM 不改。
**风险**：R3（隔离：guest 对 MSI / MSI-X 的写不再到达硬件，运行期改 VM 的 MMIO 总线，hypervisor 第一次代 guest 访问设备 BAR）。

## 目标

子票原文（契约）：

- `pci_scan` 记录 MSI / MSI-X capability。
- `pci_vdev` 维护 MSI Control / Address / Data 的影子，不写硬件；MSI-X 表与 PBA 所在页从 BAR 映射里挖掉，挂到 VM 的 MMIO 总线上陷入。
  x86 的 `map_bars` 与 arm64 的 `pt_pci_vm_assign`（以及运行期的 `pt_pci_dev_assign`）都改用挖页的辅助函数。Multiple Message Capable
  读 0，MSI-X Table Size 上限 32。
- `mmio.c` 加注销（HV-037/ARM 已经加了 `mmio_bus_unregister`，本片复用，x86 不需要别的）。
- `ptdev.c` 新增 MSI 绑定表，键为（VM, BDF, 向量），槽号 k 同时就是各家的物理句柄；与 `ptdev_lock` 共用；接进 deassign / reset / destroy。
  上限 64 个槽，加 `ponytail:` 注释。
- 新钩子 `vm_arch_msi_bind / unbind`、`iommu_arch_msi_window`，三家先给拒绝的桩：本片之后仍然没有任何 MSI 能到 guest；guest 打开 MSI
  时向量被拒绝、物理上保持关 / 屏蔽，正是 ADR-0044 对“不可投递的消息”的规定。
- `vmx-pt` 的反例改为 edu DMA 伪造 MSI（落地时按关卡②改为方案 2，见 D10）。

验收：host 测试覆盖每条规则并做变异；`make test`、`make test-linux`、x86 三项（SVM 与 VMX）全绿；`vmx-pt` 仍打印两行 `interrupt blocked`。

不做：任何一家的投递（物理 ITS、AMD-Vi IRTE、VT-d MSI IRTE、x86 MSI 注入），这些是 /ARM、/AMD、/Intel 子票。

## 现状（改前，读代码核实）

| 项 | 改前 |
|---|---|
| `pci_scan` | 只记 BAR、class、INTx 引脚；capability 链只在 `pci_vdev` 写 PCIe Device Control 时临时遍历 |
| `pci_vdev` 的 0x40 以上 | 读写原样到硬件，只扣 PCIe Device Control 的几位；guest 写的 MSI 地址 / 数据直接进设备，靠 IOMMU 挡住（ADR-0043） |
| BAR 映射 | x86 `map_bars` / `unmap_bars`（`vm_x86.c`）与 arm64 `take` 里的循环 + `unmap_bars`（`pt_pci.c`）各写一份，整块 BAR GPA = HPA |
| 静默 | x86 `quiet()` 与 arm64 `quiet()` 各写一遍命令寄存器（关 I/O / Memory / Bus Master，开 INTx Disable） |
| `ptdev.c` | 只有 INTx 表（16 项） |
| VM 的 MMIO 总线 | 8 个区间，`mmio_bus_unregister` 按起点删（HV-037/ARM） |
| `vmx-pt` 的 0x4000 | guest 自己写 edu 的 MSI capability（可重映射格式地址，handle 20 与 0x80）再触发 edu 中断 |

## 决定

### D1 扫描：按硬件给的格式记下 MSI / MSI-X

`struct pci_pdev` 加 `msi`、`msix`（capability 偏移，0 = 没有）、`msi_ctl`（Message Control，取其中的 64 位与 PVM 位）、`msix_n`
（Table Size）、`msix_tbl` / `msix_pba`（capability 里“偏移 | BIR”的原值）。不拆成 BIR 与偏移两个字段：用的时候 `& 7` / `& ~7` 就够。

MSI-X 表或 PBA 不完整落在一个已实现的内存 BAR 里时不记录 `msix`（BIR 指向没实现的 BAR、I/O BAR，或越过 BAR 末尾）。这样的设备是坏的，
挖页无从谈起；它的 MSI-X capability 照旧透传，设备发出的消息仍被 IOMMU 挡住（三家今天都挡），不比改前差。
（2026-12-28 补：但 Enable 开着的设备不发 INTx，而收回时不关它，会留给下一个 VM，见 [spec](2026-12-28-spi-ack-owner.md) 已知缺口 1。同日已修：不再透传，VM 看到 Null Capability，见 [spec](2026-12-28-msix-unfit-table.md)。）

### D2 MSI：影子，绑定成功时才写设备

| 字段 | guest 读 | guest 写 |
|---|---|---|
| ID / Next | 硬件 | 丢弃 |
| Message Control | 硬件的 64 位、PVM 位 + 影子的 Enable；MMC、MME、扩展数据位读 0 | 只留 Enable（MME 丢弃：只给 1 个向量） |
| Address / Upper / Data | 影子（Address 低 2 位读 0；Data 高 16 位读 0） | 只写影子 |
| Mask / Pending（PVM） | 硬件 | 原样写硬件（向量一一对应） |

每次写 MSI 影子后 `msi_sync`：

- 影子 Enable 为 1：`ptdev_msi_set(m, bdf, 0, addr, data)`。返回 1（新槽）→ 写设备的地址 / 数据（hypervisor 的消息），再置物理 Enable、
  清物理 MME；返回 0（已有槽，消息变了）→ 设备不动（ADR-0044 第 3 条：物理消息在绑定存续期间不变，没有 PVM 时也没有半新半旧的窗口）；
  返回 -1 → 物理 Enable 清 0。
- 影子 Enable 由 1 变 0：先清物理 Enable，再 `ptdev_msi_clear`。

“返回 1 才写设备”自然覆盖了“被拒绝之后 guest 又改成可投递的消息”：被拒绝时绑定已经不在，下一次就是新槽。

### D3 MSI-X：控制字影子 + 表页陷入

- Message Control：Table Size 读 `min(硬件, PCI_VMSIX_MAX = 32) - 1`（`ponytail:` 注释在 `pci.h`）；Enable 与 Function Mask 写影子，
  同时写硬件（Function Mask 期间硬件不发，不必逐项屏蔽）。表 / PBA 的 BIR 字读硬件。
- 表项读影子；写：地址、数据进影子，Vector Control 只留 Mask 位。写完 `msix_sync(v, i, was_on)`：
  - 现在未屏蔽 → `ptdev_msi_set(m, bdf, i, ...)`；返回 1 写设备表项的地址 / 数据；然后按结果写物理 Mask（-1 → 1，否则 → 0）。
    这一条同时覆盖“解除屏蔽”和“未屏蔽时改地址 / 数据”（规范说未定义，Linux 不这样做，ADR 要求也重绑）。
  - 刚被屏蔽 → 物理 Mask 置 1，绑定保留（避免重映射项反复分配释放）。
  - 一直屏蔽 → 什么都不做。
  - 物理 Vector Control 读-改-写，保留保留位（PCIe 规范要求软件保留）。
- PBA 读硬件，写丢弃。陷入页里表和 PBA 之外的地方读全 1、写丢弃；访问只收 4 / 8 字节且自然对齐，8 字节按低、高两个 dword 处理
  （所以一次 8 字节写“数据 + Vector Control”先更新数据再解除屏蔽）；表中第 32 项以后的向量同样读全 1。
- **只有设备在解码内存时才碰它**：每次陷入先读命令寄存器的 Memory Space 位，关着就把这次访问当作硬件丢弃（读全 1，写什么都不改）。
  原因是 hypervisor 自己访问一个不解码的 BAR，在 arm64 EL2 上可能是外部中止。见 D6 的锁。

### D4 挖页：一个通用辅助函数，两家都用

ADR 说“挖页的计算是通用辅助函数”。落地时把整个“BAR 进二级页表 + 表页上总线”放进 `pci_vdev.c`，两家原来各自的映射循环删掉：

- `pci_vdev_assign(v, m, p)`：影子置为复位后的样子（MSI / MSI-X 关、每个向量屏蔽），每个内存 BAR 按“去掉 MSI-X 页”的区间逐段
  `vm_arch_mem_region(MAP)`，再把每个洞（表页、PBA 页，相邻或重叠时合成一个）`mmio_bus_register` 到 `msix_mmio`。任何一步失败就
  `pci_vdev_release` 自己撤干净，返回 -1。
- `pci_vdev_release(v)`：逐段 `UNMAP`（arm64 的 `s2_unmap` 要求整段都映射过，所以不能再整块 BAR 一次 unmap），注销洞，清槽。deassign 与
  assign 失败用。
- `pci_vdev_drop(v)`：只注销洞、清槽。上一次 destroy 留下的槽（两家的 destroy 都不清槽，`vm_arch_dev_quiesce` 在 destroy 之后还要用）
  在下一次 create 的第一步清掉：x86 `x86_vm_pt_assign` 与 arm64 `pt_pci_vm_assign` 原来的 `= (struct pci_vdev){ 0 }` 改成它。否则
  DM 拉起的 VM2 下一次（可能是非实时、DM 自己的 PCI 总线）会在旧 BAR 地址上留着 hypervisor 的陷入区间。映射不用撤：随二级页表一起没了。
- `pci_vdev_quiesce(v)`：见 D8。

洞的计算（`holes`）：每个 BAR 至多两个洞，按起点排序，重叠或相邻就合并；再按洞把 `[0, size)` 切成至多三段映射。PCI 规范规定 MSI-X 结构
所在的 4 KB 区间里不能有别的寄存器，所以整页陷入不丢功能（与 ACRN 不同：ACRN 只陷入表页，页内表之外的部分由 hypervisor 转发给硬件）。

x86 的 `map_bars` / `unmap_bars` 与 arm64 的 `unmap_bars` 删除；`take` / `vm_arch_dev_assign` / `x86_vm_pt_assign` 改调 `pci_vdev_assign`。
x86 的总线现在每个 VM 用 vIOAPIC 与 vuart / vwdt（有配置时），arm64 至多 6 个（GICD、GICR、vuart、vwdt、vITS、ECAM）；一个带 MSI-X 的功能占 1–2 个。
总线满时注册失败，assign 被拒绝（fail-closed），不扩大 `MMIO_MAX_REGIONS`：QEMU 的 edu 没有 MSI-X，gate 里用不到。

### D5 hypervisor 访问 BAR：`pci_bar_read32 / write32`

新函数在 `common/pci/pci.c`：经 hypervisor 自己的恒等映射直接 volatile 访问（x86 头 4 GB；arm64 EL2 头 1 GB 是设备属性，`pci_place_bars`
把所有 BAR 都放在里面）。4 GB 以上读 0、写丢弃，`shortcut:` 注释写明：表在高位 BAR 的设备直通前要先映射那一页。没有做成新的 arch 钩子：
两家今天都是同一个恒等映射，`pci_cfg_read` 那样的“arch 提供访问函数”在这里只会多两份一样的代码。host 测试自己提供这两个函数（与
`pci_cfg_read` 同一个办法）。

### D6 一把 `vdev_lock`

`pci_vdev_write` 与 `msix_mmio` 在一把全局自旋锁下执行。原来 `pci_vdev` 不加锁（只有 sizing 位，乱了也只坏 guest 自己）；现在有两件事
需要它：

1. 同一个 VM 的两个 vCPU 并发：一个关掉 Memory Space，另一个正在让 hypervisor 写 MSI-X 表。不串行化的话 D3 的“先查解码”挡不住，
   EL2 会去访问一个刚停止解码的 BAR——guest 能让 hypervisor 停机。
2. 影子、绑定、设备三者一致：“改影子 → `ptdev_msi_set` → 写设备”整段不被另一个 vCPU 的写插进来。

锁序：`vdev_lock` → `ptdev_lock` → arch 的叶子锁。生命周期路径（`vm_arch_dev_quiesce`、deassign）不拿它：那时 VM 的 vCPU 都不在运行。
全局一把而不是每个功能一把：配置写和表写都很少，一把锁的代码最少（ACRN 是每个 vPCI 一把 `vpci->lock`，等价于每 VM 一把）。

### D7 绑定表：`ptdev.c` 的第二张表

```c
int  ptdev_msi_set(m, bdf, idx, addr, data, *paddr, *pdata); /* 1 新槽 / 0 重绑 / -1 拒绝 */
void ptdev_msi_clear(m, bdf, idx);
void ptdev_msi_release_dev(m, bdf);
bool ptdev_msi_irq(k);
```

- 64 项（`PTDEV_MSI_MAX`，`ponytail:` 注释：也是 x86 主机向量 0x48–0x87 的上限），线性扫描，键 (VM, BDF, 向量号)，值是 guest 的地址、数据。
  槽号 k 就是物理句柄，没有别的分配器。
- **不单独存 DeviceID**：ADR 的值里有 DeviceID，arm64 上它是 guest 的 BDF，现在等于主机 BDF；`ptdev_msi_irq` 直接把 `bdf` 当 devid 交给
  `vm_arch_inject_msi`。有虚拟 BDF 时再加字段。
- 新槽 arch 拒绝：不留任何东西，arch 也保证重映射项 k 里什么都没写。**已有槽重绑被拒绝：释放这个槽**（`vm_arch_msi_unbind`）——旧消息不是
  guest 现在要的，保留它就是把中断按 guest 已经放弃的目标投递。调用方随后把向量物理屏蔽 / 关 MSI。
- `ptdev_release_vm`（destroy）与 `ptdev_reset_vm`（reset，以及 HC 设亲和时）清掉该 VM 的全部 MSI 绑定；INTx 那半照旧（reset 是解绑后重绑）。
  MSI 不重绑：复位后 guest 从“MSI 关”开始，影子也已清零（D8）。
- `ptdev_msi_irq(k)`：锁内拷出，锁外 `vm_arch_inject_msi`；空槽返回 false（与释放竞争，丢弃）；越界 k 返回 false。不另设丢弃计数器：返回值给
  arch 的分派，计不计数由它定（ADR 说计数；本片没有调用者，留给 /ARM、/AMD）。注入失败只忽略（guest 自己的表翻译不出）。

### D8 生命周期：`pci_vdev_quiesce`

两家的 `quiet()` 只剩打印（日志前缀不同，expect 文件依赖它），动作统一到 `pci_vdev_quiesce`，顺序按 ADR-0044“quiesce → 解绑 → iommu_release”：

1. guest 留着未屏蔽的 MSI-X 向量，在设备还解码时物理屏蔽（不解码就跳过：写不进去，见 D3）；
2. 命令寄存器关 I/O / Memory / Bus Master，开 INTx Disable（原来两家的那一行）；
3. 物理 MSI Enable 清 0；MSI-X Enable 清 0、Function Mask 置 1；
4. `ptdev_msi_release_dev`；
5. 影子回到复位后的样子（sizing 也清）。

调用点不变：`vm_arch_dev_quiesce`（reset、destroy）与 deassign。deassign 之后 `pci_vdev_release`，最后 `iommu_release`。destroy 的顺序是
`vm_arch_dev_quiesce` → `iommu_vm_release` → `ptdev_release_vm`：绑定在 quiesce 里就已经按设备释放了，`ptdev_release_vm` 再清一遍是兜底。

### D9 钩子与桩

```c
int  vm_arch_msi_bind(m, bdf, idx, k, addr, data, *paddr, *pdata);  /* vm.h */
void vm_arch_msi_unbind(bdf, idx, k);
bool iommu_arch_msi_window(*iova, *pa);                              /* iommu.h */
```

- x86 的实现放在厂商中立的 `vm_x86.c`，一份给 SVM 与 VMX：bind 返回 -1，unbind 空；`iommu_arch_msi_window` 返回 false 且以后也不变
  （x86 的 MSI 是对 0xFEExxxxx 的中断请求，走中断重映射，不进 DMA 页表）。/AMD 再经 `vendor.h` 的 `x86_iommu_msi` 选厂商。
- arm64 的放在 `guest/vm.c`（不分 `CONFIG_ARM_SMMUV3`）：bind -1，unbind 空，window false。/ARM 换成物理 ITS 与门铃页。
- `iommu.c` 现在就调 window：VM 的第一个设备在映射 RAM（或镜像）之后、attach 之前，若 arch 给了窗口就映射那一页（4 KB）；映射失败同 RAM
  映射失败（`unmap_all`，拒绝）。rebase 到“直通 DMA 与 INTx”之后，DM 拉起的 VM 也有域（attach 前按 Stage-2 镜像 RAM）：窗口在同一处、镜像之后映射，静态与 DM 拉起的 VM 一样。
- 钩子契约表加两行，钩子数 38 → 41。

### D10 `vmx-pt` 的反例：源校验移到 hypervisor 的启动自检，guest 只伪造 handle 0x80

本片之后 guest 写 edu 的 MSI capability 只进影子，edu 的 MSI 保持关（bind 被拒绝），原来 guest 编程 edu MSI 的 0x4000 检查不再能
让设备发出可重映射格式的请求。ADR 设想改用 edu 的 DMA 写中断地址区来伪造；第一轮（r1）这样做后 `vmx-pt` 失败，原因在 QEMU 9.2：
edu 的 DMA 不带 requester ID（`MEMTXATTRS_UNSPECIFIED`），`vtd_mem_ir_write` 用 SID 0xffff，`vtd_irte_get` 对它**跳过 IRTE 的
源校验**——伪造的 handle 20 被送达 VM1，伪造的 handle 0x80 的故障显示 `dev 0xffff`。真机上 DMA 写中断区带设备自己的 requester ID；
这是模型限制，记在 [调试笔记](../../debug/2026-12-05-qemu-vtd-dma-msi-sid.md)。

架构师的决定（关卡②，方案 2）：

- **源校验由 hypervisor 自己做**：`tests/x86/pt_dma_test.h` 的 `pt_dma_msi_sid`（只在 VT-d 构建，按 `x86_virt_name` 区分）在 guest 运行
  之前直接写 edu 的 MSI capability，从 edu 自己的 requester ID（0x20）发两条可重映射格式消息：handle 20（I/O APIC 引脚的 IRTE，
  SVT / SID 拒绝：`reason 0x26`）与 handle 0x80（没有 IRTE：`reason 0x22`），最后把 MSI Enable 恢复为关。expect 的两行
  `dev 0x20 ...` 原样保留，含义不变。
- **故障记录溢出在测试顺序里解决**：QEMU 只有一个故障记录寄存器，启动时轮询定时器还没跑过，自检前几步的 DMA 故障占着记录。
  每条消息之前先忙等两个 100 Hz 轮询周期，再手动跑 `hv_timer_expire`（定时器中断本来做的事），由 `vtd.c` 的 `fault_drain` 照常
  报告。故障路径本身没错，没有改。顺带查清了 [AMD-Vi 笔记](../../debug/2026-12-05-amdvi-detach-iv.md) 里 VT-d 上句柄 0x40
  没有故障行的原因：同一个溢出。
- **guest 只伪造 handle 0x80**：先把 guest RAM 里的 0 拷进 edu 缓冲区 `0x40010`，再 DMA 4 个字节到 `0xFEE00010 | 0x80 << 5`；
  expect 加 `dev 0xffff handle 0x80 reason 0x22`；guest 仍断言没有中断到达（`nint` 停在 2）。长度用 4：8 字节会被拆成两个 4 字节
  请求，第二个的地址第 2 位（handle[15]）为 1。`DMA` 宏加 `len` 参数（默认 8），目的地址先 `movl` 进寄存器（零扩展：`movq $imm32`
  对 0xFEE... 会符号扩展）。

AMD 的 `pt` 场景没有 0x4000 段（`VTD` 宏只在 VMX 构建定义），不变。hypervisor 自己的 `pt_dma_msi`（`pt_dma_test.h`）直接写配置空间，
不经 `pci_vdev`，也不变。

## 时序

```mermaid
sequenceDiagram
    participant G as guest vCPU
    participant T as 陷入（x86 cfg_port / arm64 ecam_access / MMIO 总线）
    participant V as pci_vdev.c（vdev_lock）
    participant P as ptdev.c（ptdev_lock）
    participant A as vm_arch_msi_bind（本片：拒绝）
    participant D as 设备
    G->>T: 写 MSI-X 表项 0 的地址 / 数据
    T->>V: msix_mmio（表页不在二级页表里）
    V->>V: 设备在解码？是：只改影子
    G->>T: 写 Vector Control = 0（解除屏蔽）
    T->>V: msix_mmio → msix_sync
    V->>P: ptdev_msi_set(m, bdf, 0, addr, data)
    P->>A: bind(m, bdf, 0, k, ...)
    A-->>P: -1（本片）
    P-->>V: -1，不留绑定
    V->>D: 物理 Vector Control 的 Mask 置 1（保留位不动）
    Note over V,D: 以后的子票：返回 1 → 先写 hypervisor 的消息再解除屏蔽
    G->>T: 写 MSI Control = Enable
    T->>V: pci_vdev_write → msi_sync
    V->>P: ptdev_msi_set(m, bdf, 0, ...)
    P-->>V: -1
    V->>D: 物理 MSI Enable 保持 0
    Note over G,D: reset / destroy / deassign
    T->>V: pci_vdev_quiesce：屏蔽向量、命令寄存器、MSI / MSI-X 关、FM 置 1
    V->>P: ptdev_msi_release_dev(m, bdf)
    V->>V: 影子复位
```

```mermaid
classDiagram
    direction LR
    class pci_pdev {
        bdf, bar[6]
        msi, msi_ctl（新）
        msix, msix_n, msix_tbl, msix_pba（新）
    }
    class pci_vdev {
        p, m（新）
        sizing
        msi_ctl, msi_addr, msi_data（新）
        msix_ctl, msix[32]（新）
        pci_vdev_read / write()
        pci_vdev_assign / release / drop / quiesce()（新）
        msix_mmio()（静态，表页陷入）
    }
    class ptdev_c["ptdev.c"] {
        table[16]：INTx
        msi[64]：vm, bdf, idx, addr, data（新）
        ptdev_msi_set / clear / release_dev / irq()（新）
        ptdev_release_vm / reset_vm()：两张表
    }
    class iommu_c["iommu.c"] {
        iommu_assign：RAM，再 MSI 窗口（新）
    }
    class hooks["arch 钩子（新）"] {
        vm_arch_msi_bind / unbind
        iommu_arch_msi_window
    }
    class x86["vm_x86.c"] {
        map_bars 删除
        x86_vm_pt_assign / vm_arch_dev_assign → pci_vdev_assign
        quiet → pci_vdev_quiesce
        桩：bind -1，window false
    }
    class arm64["pt_pci.c / vm.c"] {
        unmap_bars 删除
        take → pci_vdev_assign
        quiet → pci_vdev_quiesce
        桩：bind -1，window false
    }
    class mmio_c["mmio.c"] {
        mmio_bus_register / unregister（已有）
    }
    pci_vdev --> pci_pdev
    pci_vdev --> ptdev_c : 消息变化 / 屏蔽
    pci_vdev --> mmio_c : 表页
    ptdev_c --> hooks
    iommu_c --> hooks
    x86 --> pci_vdev
    arm64 --> pci_vdev
    hooks <|.. x86
    hooks <|.. arm64
```

## 设计模式检查（GoF，对照 ADR-0044）

ADR-0044 已做的检查原样成立，落地时没有引入新模式：

- **复用 Proxy**：`pci_vdev` 仍是配置空间的保护代理，MSI / MSI-X 只是多了影子字段；没有另建 vMSI 对象（ACRN 也是 `pci_vdev` 里的
  `msi` / `msix` 两个成员）。
- **复用 Bridge**（ADR-0015 编译期钩子）：三个新钩子，没有弱符号默认实现；x86 一份实现给两个厂商，与 `vm_arch_ptdev_bind` 同一层级。
- **复用 Chain of Responsibility**：MSI-X 页挂在 VM 的 MMIO 总线上，与 ECAM、vITS 同一分派；撤销用已有的 `mmio_bus_unregister`。
- **形状沿用**：绑定表是 `ptdev.c` 的“固定数组 + 一把锁 + 线性扫描”第二份。
- **本片新增的通用辅助函数不是模式**：`pci_vdev_assign / release / drop / quiesce` 把两家重复的映射循环与静默合成一份（删掉了
  `map_bars`、两份 `unmap_bars`、两份命令寄存器写），这是去重，不是加间接层。
- **放弃**：Template Method（让两家只提供“映射一段”的钩子、通用代码驱动流程）——`vm_arch_mem_region` 已经是通用钩子，直接调就行；
  Strategy（按架构选 BAR 访问函数，D5）——两家是同一个恒等映射；Observer、State——同 ADR。

## 与参照的差异（ACRN `hypervisor/dm/vpci/`）

| ACRN | 做法 | 这里 |
|---|---|---|
| `vmsi.c` `write_vmsi_cap_reg` / `remap_vmsi` | 每次写 MSI capability 先关物理 MSI，再整体 `remap_vmsi`；MME ≠ 0 时不重映射；`init_vmsi` 把 MMC / MME 从虚拟配置空间清掉 | 不关物理 MSI：已绑定的重绑只改重映射项，设备的消息不变（ADR-0044 第 3 条）；MME 写入直接丢弃（只给 1 个向量），MMC 读 0 |
| `vmsi.c` | 整个配置空间有一份 `vcfg` 影子 | 只影子 MSI 的控制 / 地址 / 数据与 MSI-X 控制字，其余照旧透传或按 HV-027 的规则 |
| `vmsix.c` `read_vmsix_cap_reg` | Table Size 读物理值（断言 ≤ 一页 256 项） | 读 `min(硬件, 32)`，表影子是定长数组 |
| `vmsix.c` `rw_vmsix_table` | 只陷入表所在的页；页内表之外（含同页的 PBA）由 hypervisor 转发给物理 BAR | 表页与 PBA 页都陷入；页内别处读全 1、写丢弃（规范保证没有别的寄存器）；PBA 读硬件 |
| `pci_pt.c` `remap_one_vmsix_entry` | 每次表写都先物理屏蔽、再按影子重映射并写全部四个字 | 只在屏蔽状态变化或未屏蔽时改消息才动；物理消息只在新槽时写；Vector Control 读-改-写保留位 |
| `pci_pt.c` | 访问物理表前不查命令寄存器；`vpci->lock` 每 VM 一把 | 先查 Memory Space（arm64 EL2 访问不解码的 BAR 会中止）；全局一把 `vdev_lock` |
| `assign.c` `ptirq_prepare_msix_remap` | 每向量一个 `ptirq_remapping_info`，另分主机 irq 与 IRTE（位图） | 槽号即句柄，64 项，表满即拒绝；DeviceID 不单存 |
| `pci_pt.c` `vdev_pt_map_msix` | `ept_del_mr` 从已映射的 BAR 里删掉表页 | 先算洞、只映射洞外的段（arm64 的 `s2_unmap` 要求整段映射过，删页再整块 unmap 会失败） |

xvisor、bao 没有 PCI MSI 直通。Xen（`x86/hvm/vmsi.c`、`drivers/passthrough/vtd/intremap.c`）的对照见 ADR-0044。

## C 编码规范（ACRN 指南）的例外

- **C-CU-02**（一个函数只有一个 return）：`msi_read`、`msix_dword`（按偏移分支直接返回）、`msi_sync`、`msix_sync`（关 / 屏蔽分支提前返回）、
  `holes`（没有 MSI-X 时返回 0）、`ptdev_msi_irq`（越界与空槽）有多个 return。与同文件已有的 `bar_mask`、`pcie_cap` 一致；改成单出口
  要给每个分支多一个结果变量，不更清楚。
- **C-TY-13**（强制转换作用于操作数而不是算术表达式）：`(u32)((a - tbl) / 16U)`、`(u32)(pa >> 32)` 这类把 64 位偏移 / 地址截成 32 位的写法，
  与 `pci.c` 已有的 `(u32)(at >> 32)` 一致；值域已由前面的范围检查限定。

其余新代码按指南：无递归、无 VLA、无 `goto`、显式无符号常量、循环变量不在循环体内改。

## 测试

- host（`make host-test`）：
  - `pci_vdev_test`（124 项）：MSI 控制字（MMC 读 0、64 位取硬件、MME 写入丢弃且设备的 MME 被清掉）、地址 / 数据只进影子、
    使能时绑定并写 hypervisor 的消息、重绑不碰设备、拒绝时设备 MSI 关而 guest 仍读到自己的值、关闭时先关设备再 `ptdev_msi_clear`、
    32 位 + PVM 的 Mask / Pending 透传；MSI-X 控制字（Table Size 截到 32、Enable / FM 同时写硬件）、表项影子、解除屏蔽时绑定 + 写消息 +
    解除物理屏蔽（保留位不动）、屏蔽时保留绑定、屏蔽期间改消息再解除屏蔽不重写设备、未屏蔽时改消息也重绑、拒绝时保持屏蔽、重绑被拒绝时
    重新屏蔽、第 32 项以后 / 表外 / 不对齐 / 2 字节访问、PBA 读硬件写丢弃、不解码时一切丢弃；挖页：相邻的表与 PBA 合成一个洞、
    PBA 在前且分开时两个洞三段、PBA 在另一个 BAR、二级页表或总线拒绝时撤干净、`drop` 只注销；quiesce 的顺序与结果（屏蔽、命令寄存器、
    MSI / MSI-X 关、FM、释放时设备已停、影子复位、不解码时不碰表）。
  - `ptdev_test`（111 项）：新槽返回 1 与 arch 的消息、重绑同槽返回 0、不同向量 / 不同 VM 不同槽、到达时注入最新的 guest 消息且
    devid = BDF、空槽与越界不注入、新槽被拒绝不留东西、重绑被拒绝释放槽、clear 只清那个向量、64 槽满后不问 arch 就拒绝而已有绑定仍能重绑、
    release_dev 只清那个 VM 的那个功能、reset 与 destroy 清该 VM 的 MSI 而不动别的 VM。
  - `pt_pci_test`（123 项）：扫描记录 MSI / MSI-X（含 BIR 指向未实现 BAR、表越过 BAR 末尾时不记）；运行期 assign 时 BAR4 挖掉表页
    （映射 `+0x1000` 起 `0x3000`）、表页注册到总线、ECAM 读到截断后的 Table Size；quiesce 关 MSI-X 置 FM 并释放绑定；deassign 注销表页；
    destroy 后表页留在总线上，直到下一次 create 的 `pt_pci_vm_assign` 清掉。
  - `iommu_test`（105 项，含 develop 新加的）：有窗口时第一个设备映射 RAM 后映射窗口再 attach、第二个设备不重复映射、窗口映射失败时
    清空域并拒绝；DM 拉起的 VM 的域在镜像之后也映射窗口。
- 变异：44 个，每条新检查一个，在仓库之外的副本里逐个改、跑对应的 host 测试、还原，全部被测试抓到。覆盖：扫描（不查 BAR 范围、
  不记控制字）；MSI（MMC 不清、MME 保留、地址写进设备、拒绝时设备仍开、重绑重写设备、先清绑定再关设备、设备的 MME 不清）；MSI-X
  （Table Size 不截、控制字 / 屏蔽不写设备、拒绝仍解除屏蔽、重绑重写消息、保留位丢失、一直屏蔽也动设备、PBA 可写 / 不读硬件、
  不查解码、不查对齐）；挖页（不合并、不排序、漏 PBA、洞被映射、assign 失败不撤、drop 不注销）；quiesce（不屏蔽向量、不查解码、
  MSI 不关、FM 不置、先释放绑定、影子不清）；绑定表（重绑被拒绝仍保留、新槽报 0、不查满、键不含 VM、clear 不看向量号、
  release_dev 清全部、reset / destroy 不清 MSI、空槽也注入、devid 不是 BDF）；`iommu_assign` 不映射窗口；arm64 create 不清旧槽。
  变异过程中补了两处：MSI 控制字读影子的全部位（原来读时再与 Enable 一次，掩盖了“写时没去掉 MME”）、`msix_dword` 去掉一个多余的
  条件（`msix_sync` 自己区分三种情况）。
- QEMU：`make test`、`make test-linux`、x86 的 `test-x86` / `test-x86-linux` / `test-x86-dm`（SVM 与 VMX）。`vmx-pt` 的两行
  `dev 0x20` `interrupt blocked` 由 hypervisor 的启动自检产生，guest 的 DMA 伪造产生 `dev 0xffff` 一行（D10）。
- 变异（gate）：I/O APIC 的 IRTE 不置 SVT（`vtd_tbl.c` 的 `IRTE_SVT_SID`）→ `reason 0x26` 一行消失，`vmx-pt` 失败。

## 结果

最终一轮（r7，2026-12-05，基于 develop 9391e81，日志在 artifact 目录 `h334/logs/`）。第一轮（r1）的 `vmx-pt` 失败与处理见 D10。

| gate | rc | 证据 |
|---|---|---|
| `make host-test` | 0 | pci_vdev 124、ptdev 111、pt_pci 123、iommu 105 项全过 |
| `make` / `make dm` / `make -s dm-x86` / `check-arch-boundary` | 0 | |
| `make test-x86`（SVM） | 0 | 11 个 PASS，含 `pt.txt` |
| `make test-x86 X86=vmx` | 0 | 11 个 PASS；`vmx-pt` 有 `dev 0x20 handle 0x14 reason 0x26`、`dev 0x20 handle 0x80 reason 0x22`（启动自检）与 `dev 0xffff handle 0x80 reason 0x22`（guest 伪造） |
| `make test-x86-linux`（SVM / VMX） | 0 / 0 | `x86 Linux PASS` |
| `make test-x86-dm`（SVM / VMX） | 0 / 0 | `x86 DM PASS` |
| `make test` | 0 | `ALL PASS`；唯一的 `FAIL` 是预期的 `service reported quiescence FAIL` |
| `make test-linux` | 0 | `Linux XVM PASS` |

## 已知缺口

- **没有任何投递**：三家的 bind 都拒绝，guest 打开 MSI / MSI-X 得到的是被屏蔽的向量（与改前“发出去被 IOMMU 挡住”效果相同）。
- **x86 的 create 时清槽、静默、运行期 assign 只有 gate 覆盖**：`vm_x86.c` 没有 host 测试；gate 里 edu 没有 MSI-X，表页陷入在 QEMU 上
  不经过（MSI-X 的端到端留给 /AMD 的 virtio-blk-pci）。
- **设备的电源状态**：hypervisor 只查 Memory Space 位；guest 把设备放进 D3hot 或正在 FLR 时访问表页仍会碰 BAR（QEMU 不模拟，真机前要加
  PMCSR 检查或改成只在绑定成功时访问）。
- **4 GB 以上的 MSI-X 表**：`pci_bar_*` 读 0 写丢弃（`shortcut:`）。
- **MMIO 总线 8 个区间**：带 MSI-X 的功能多占 1–2 个，满了 assign 被拒绝。
- **没有单独的 DeviceID 字段**：虚拟 BDF 落地时加。
