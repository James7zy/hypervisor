# HV-021：ARM 虚拟 ITS 与 LPI（DM 拉起的 VM 用 MSI-X）

**状态**：已实现（2026-12-04，时间盒 6 小时内完成）；host 测试、`make test`、`make test-linux` 与 x86 三项 gate 全绿。
**Linear**：H-138（HV-021 vITS/LPI）。
**架构覆盖**：arm64 vGIC 新增 `vgic/vgic_its.c`（GITS 帧 + 命令队列 + 表查找），GICD/GICR 的 LPI 部分；通用 hypercall 层一个
arch 钩子；HSM 一个 ioctl；DM 的 PCI 核心加 MSI-X，ivshmem 加 doorbell 与 MSI-X，arm64 设备树加 ITS 节点。
**ABI**：1.10。`HC_VM_INJECT_MSI`（0x0403，ABI 1.0 起保留、一直答 ENOSYS）开始派发；HSM ioctl 31 `INJECT_MSI`。
**风险**：R3。中断虚拟化，且 hypervisor 按 guest 写的地址读写 guest 内存（命令队列、设备表、ITT、collection 表、LPI 配置表）。
**不做**：GICv4 直接注入、物理 ITS 直通、VM1（静态 VM）和 Service VM 的 MSI、x86 的 MSI（x86 钩子答 ENOSYS）。

## 架构师决定

1. **谁有 vITS**：只有 post-launched VM（`load_order == VM_LOAD_POST_LAUNCHED`，即 DM 拉起的 VM2）。只有它们的 GICD_TYPER
   报 LPIS、IDbits = 14 位，GICR_TYPER 报 PLPIS，总线上才有 GITS 帧。静态 VM 与 Service VM 的 vGIC 读到的寄存器不变。
2. **ITS 帧地址**：QEMU virt 的 `0x08080000`（128 KB，两个 64 KB 帧），在 GICD 与 GICR 之间，board 的 GIC 2 MB 窗口里，
   任何 VM 的 Stage-2 都不映射它，访问必然陷入。
3. **表放在 guest 内存里（Xen 的做法）**：设备表（BASER0）、collection 表（BASER1）、ITT（MAPD 给的地址）都是 guest 分配、
   hypervisor 按 8 字节表项读写的 guest 内存。hypervisor 只缓存 LPI 配置（优先级/使能字节，每 VM 8192 字节），按 INV/INVALL/
   EnableLPIs 刷新——与硬件“配置可缓存、INV 后才生效”的语义一致。
4. **guest 内存访问的边界（R3 核心）**：所有表访问都经过一个函数 `its_mem()`：8 字节对齐（因而不跨页）、在 VM 的 RAM 窗口
   `[mem_base, mem_base + mem_size)` 内、`vm_arch_gpa2hpa` 能翻译（即 VM 的 Stage-2 确实映射了它），然后经
   `cpu_arch_map_ram` 访问。窗口外（例如 ivshmem 的 BAR2、MMIO、其他 VM 的内存）一律拒绝，命令按错误跳过并计数。
   每张表的表项下标还要在 guest 宣告的表大小内（BASER.Size、MAPD 的 ITT Size、PROPBASER.IDbits）。
5. **MSI 信号路径**：DM 用 `HC_VM_INJECT_MSI`：a1 = vmid，a2 = MSI 地址，a3 = 数据（EventID），a4 = DeviceID（ARM 的旁路信息，
   PCI 上是 BDF；x86 忽略、MBZ）。地址必须是该 VM 的 `GITS_TRANSLATER`（`0x08090040`），否则 EINVAL；表翻译不了（设备未映射、
   事件未映射或已 DISCARD、collection 无效、LPI 超范围、目标 redistributor 没开 EnableLPIs）则丢弃、计数并答 **ENODEV**——
   DM 据此统计“被拒绝”的 MSI。用保留的 0x0403 而不是 0x0109：编号早就为“ACRN inject_msi”预留，形态一致（ACRN 只有地址+数据，
   ARM 需要多一个 DeviceID）。guest 自己（CPU）写 `GITS_TRANSLATER` 忽略：CPU 写没有 DeviceID 旁路。
6. **不走 irqfd**：irqfd 只脉冲一条 virq 线，没有 DeviceID/EventID；ivshmem 的 doorbell 本来就是 DM 同步处理的 io_req，DM 在
   处理里直接调 INJECT_MSI 最短。以后 virtio-pci 的 MSI-X 走 irqfd 时再给 irqfd 加 MSI 形态（后续缺口）。
7. **端到端设备**：ivshmem（DM-016）从 ivshmem-plain 变成带 doorbell 的形态：BAR0 偏移 0x0C 的 Doorbell 寄存器、BAR1 的 MSI-X
   表（1 个向量）+ PBA。IVPosition = 0；写 Doorbell 的 peer 字段等于自己（0）时，DM 发该向量的 MSI-X（自环）。
   ARM VM2 的 PCI 总线上只有它是 DM 的 PCI 设备（virtio 在 ARM 上走 virtio-mmio），这是最干净的端到端。Linux 没有 ivshmem 驱动，
   gate 用一个 VM2 里的小模块 `ivshmem_msix.ko`（`pci_alloc_irq_vectors(..., PCI_IRQ_MSIX)` + `request_irq`）绑定，doorbell 用现有
   `mmio_peek.ko` 写。
8. **命令子集**：MAPD、MAPC、MAPTI、MAPI、INV、INVALL、SYNC、DISCARD。其余（MOVI、MOVALL、INT、CLEAR 及 GICv4 命令）不支持：
   跳过并计入 `cmd_err`，不 stall 队列（Linux 不会因此卡住）。Linux 只在改 MSI 亲和性时发 MOVI——不改亲和性的 guest 不受影响；
   改了的，LPI 仍投递到 MAPTI 时的 vCPU（后续缺口）。INT 与 CLEAR 已由 [vITS INT/CLEAR](2026-12-12-arm-vits-int-clear.md) 补上。
9. **LPI 投递复用 vGIC 的 pending 集合与 LR 放置**：每个 vCPU 加一个 8192 位的 `lpi_pend` 集合（与 `spi_pend` 同一把 `spi_lock`），
   `vgic_inject_spi()` 扩展到 LPI 范围，`vgic_flush()` 按缓存的使能位取出，`vgic_lr_place()` 原样放置（vINTID 16 位够 8192..16383）。
   优先级用 LR 放置的固定 0xA0（ponytail：Linux 的 LPI 默认优先级就是 0xA0，见代码注释）。
10. **设备树与 DeviceID**：DM 给 GIC 节点加 `its@8080000` 子节点（`arm,gic-v3-its`、`msi-controller`、`#msi-cells = <1>`，
    phandle 3），`pcie@3f000000` 加 `msi-map = <0 &its 0 0x100>`：bus 0 的 RID（bus << 8 | dev << 3 | fn）原样作 DeviceID，
    正好是 `GITS_TYPER.Devbits` 的 8 位。DM 发 MSI 时用同一个公式算 devid。实时 VM 的最小树没有 PCI，也不加 ITS 节点。
11. **VM 复位**：`vm_reset` 原来不复位 vGIC 分发器（guest 自己重新初始化）；但 Linux 拒绝使用一个启动时 `EnableLPIs` 已置位的
    重分发器（“Booted with LPIs enabled”）。所以 `vcpu_arch_reset`（vCPU0，create 与 reset 都走）调 `vgic_vm_lpi_reset`：清各
    重分发器的 EnableLPIs 与 PENDBASER，并在 ITS 锁下重置整个 vITS。
12. **x86**：`HC_VM_INJECT_MSI` 回 ENOSYS；DM 的 `pci_msix_supported()` 在 x86 返回 false，ivshmem 在 x86 上保持 ivshmem-plain
    （没有 BAR1），x86 gate 的 BAR 与统计行都不变。ABI 1.10 两个架构同时升，x86 gate 镜像只换 `hsm.ko` 与 `hyper-dm`。

## 寄存器与表项格式

| 寄存器 | 实现 |
|---|---|
| GITS_CTLR | Enabled（bit0）可写；Quiescent（bit31）恒 1（命令同步处理） |
| GITS_IIDR | 0x43B（ARM） |
| GITS_TYPER | Physical=1，ITT_entry_size=8 字节，IDbits=16 位，Devbits=8 位（总线 0 的 BDF），PTA=0，HCC=0，CIL=0 |
| GITS_CBASER | 原样存（Valid、地址、Size）；Indirect 等无关位保留 Linux 写入的值 |
| GITS_CWRITER / CREADR | 写 CWRITER 时（ITS 已使能、CBASER 有效）立即处理到 CWRITER，CREADR 跟上 |
| GITS_BASER0 / 1 | Type = Device / Collection、Entry_Size = 8 只读；Indirect 读 0；其余位可写回读 |
| GITS_BASER2..7 | 读 0、写忽略 |
| GITS_TRANSLATER | 地址 = DM 必须给的 MSI 地址；CPU 写忽略 |
| GICD_TYPER | vITS VM：LPIS=1，IDbits=14 位 |
| GICR_TYPER | vITS VM：PLPIS=1，CommonLPIAff=0（所有 redistributor 共用一张配置表） |
| GICR_CTLR | EnableLPIs（bit0）；0→1 时整表刷新配置缓存 |
| GICR_PROPBASER | 每 VM 一份（CommonLPIAff=0），读回写入值 |
| GICR_PENDBASER | 每 redistributor 存、读回；pending 状态在 hypervisor 里，不写 guest 的 pending 表 |

> 2026-12-26 补：上表中 GITS_CBASER、GITS_BASER0/1、GICR_PROPBASER、GICR_PENDBASER 的属性字段（InnerCache、OuterCache、Shareability）不再原样读回，规整成 EL2 实际用的属性，见 [vITS 表属性](2026-12-26-arm-vits-table-attributes.md)。

表项（都是 8 字节，小端）：
- 设备表项（DeviceID 下标）：bit63 Valid，[51:8] ITT 地址，[4:0] EventID 位数 − 1。
- collection 表项（ICID 下标）：bit63 Valid，[15:0] 目标 vCPU（PTA=0 时 RDbase 是处理器号，即 vCPU 下标）。
- ITT 表项（EventID 下标）：bit63 Valid，[47:32] ICID，[31:0] LPI INTID。

## 设计模式检查（GoF）

- **复用**：GITS 帧挂在现有 MMIO 总线上（`mmio_bus_register`，与 GICD/GICR、vuart、vwdt 同一种处理器函数表形态）；LPI 投递复用
  vGIC 的 pending 集合 + `vgic_flush` + `vgic_lr_place`（与 SGI/SPI 同一放置策略）；hypercall 表加一行 + 一个 `vm_arch_*` 钩子
  （ADR-0015 的 arch 钩子，即 Template Method 的 C 形态）；DM 侧 MSI-X 沿用 ACRN 的名字 `pci_emul_add_msixcap` /
  `pci_generate_msix` / `pci_emul_msix_tread/twrite`，设备回调表（Strategy）不变。
- **选用**：命令队列用一张按命令号分派的 `switch`（Command 模式的最朴素形态，与 Xen `vgic_its_handle_cmds` 相同）。
- **放弃**：为表访问引入“内存访问器”接口以便测试（Bridge/Adapter）——host 测试直接链接假的 `vm_arch_gpa2hpa` /
  `cpu_arch_map_ram`（fake_arch 已有的做法），不加间接层；也不为 ITS 设计一个可插拔后端（物理 ITS 直通不在范围）。

## 与参照实现的差别

| 参照 | 做法 | 这里 |
|---|---|---|
| Xen `vgic-v3-its.c` | 表在 guest 内存；`vgic_access_guest_memory` 走 p2m；命令出错就停止处理 | 表在 guest 内存（同）；访问先限定在 VM 的 RAM 窗口再走 Stage-2（更严）；出错跳过该命令继续（Linux 不处理 stall） |
| Xen | 每 LPI 一个 `pending_irq`（radix 树） | 每 vCPU 一个位图 + 每 VM 一个配置缓存，复用 SPI 的 pending/flush |
| Xen | DeviceID 来自物理设备（直通） | DeviceID 由 DM 随 MSI 一起给出（模拟设备） |
| KVM `vgic-its.c` | 表在 hypervisor 内部链表，只在迁移时存回 guest 内存 | 不搬：guest 编程的表就是事实来源，hypervisor 内存不随设备数增长 |
| ACRN | `hcall_inject_msi`（地址+数据，x86 vLAPIC） | 同一编号的形态，多一个 DeviceID 参数 |
| xvisor | 没有 vITS | — |

## 时序

```mermaid
sequenceDiagram
    participant G as VM2 Linux
    participant HV as hypervisor (vITS)
    participant H as Service VM HSM
    participant DM as hyper-dm (ivshmem)
    G->>HV: GITS_CBASER/BASERn, GICR_PROPBASER, EnableLPIs
    G->>HV: 写命令到队列 + CWRITER (MAPD/MAPC/MAPTI/INV/SYNC)
    HV->>HV: its_mem() 读命令, 写设备表/collection 表/ITT (RAM 窗口内)
    G->>DM: ECAM 写 MSI-X 表项 + 使能 (io_req)
    G->>DM: BAR0 Doorbell 写 (io_req)
    DM->>H: ioctl INJECT_MSI(devid, addr, data)
    H->>HV: HC_VM_INJECT_MSI
    HV->>HV: 设备表 -> ITT -> collection -> vCPU, LPI
    HV->>G: vgic_inject_spi(LPI) -> lpi_pend -> vgic_flush -> LR
    G->>HV: ICC_IAR/EOI (LR 里的 vLPI)
```

## 类图

```mermaid
classDiagram
    class vm_arch {
        vgicv3_dist vgicd
        vgicv3_redist vgicr[]
        vits its
    }
    class vits {
        spinlock lock
        u32 ctlr
        u64 cbaser, cwriter, creadr
        u64 baser[2]
        u64 propbaser
        u8 lpi_cfg[8192]
        u32 dropped, cmd_err
    }
    class vcpu_arch {
        u64 spi_pend[16]
        u64 lpi_pend[128]
    }
    class vgic_its_c {
        vits_mmio_handler()
        vits_inject_msi()
        its_mem()
    }
    class vgic_c {
        vgic_inject_spi()
        vgic_flush()
    }
    vm_arch *-- vits
    vgic_its_c --> vits
    vgic_its_c --> vgic_c : LPI pending
    vgic_c --> vcpu_arch
```

## 验收

1. host 测试（`tests/host/vits_test.c`）：命令子集的语义（MAPD/MAPC/MAPTI/MAPI/INV/INVALL/DISCARD/SYNC、未知命令计数）、翻译成功
   与各种丢弃；**恶意表地址**：BASER/CBASER/ITT/PROPBASER 指向 RAM 窗口外、窗口内但 Stage-2 未映射、表项下标越过宣告的大小、
   队列 CWRITER 越界——hypervisor 都不读写窗口外（假的 `cpu_arch_map_ram` 记录每个访问的地址并断言在 RAM 内）。
2. `make test-linux`：VM2 的 `/proc/interrupts` 有 ITS 的 MSI-X 行（Linux 6.12 的芯片名是 `ITS-PCI-MSIX-0000:00:01.0`）（ivshmem 的 MSI-X 向量），doorbell 后计数增加；
   负例：guest 把 MSI-X 表项的数据改成没映射的 EventID，doorbell 后计数不变、DM 的“被拒绝”计数增加；改回后又能投递；
   卸载模块后（Linux 发 DISCARD + MAPD V=0）强行重新使能 MSI-X 再 doorbell，仍被拒绝。
3. 其余 gate 全绿（`make test`、x86 三项、`make host-test`）。

## 后续缺口（不在本片）

- MOVI/MOVALL/INT/CLEAR；命令出错 stall + GITS_CREADR.Stalled。INT 与 CLEAR 已由 [vITS INT/CLEAR](2026-12-12-arm-vits-int-clear.md) 补上。
- LPI 优先级取自配置表（现固定 0xA0）。
- pending 表（PENDBASER）不回写 guest 内存；guest 读 pending 表看不到 hypervisor 的 pending 状态。
- virtio-pci（x86 已有）在 ARM 上与 MSI-X；irqfd 的 MSI 形态。
- x86 的 `HC_VM_INJECT_MSI`（vLAPIC MSI）。
