# ARM64 缺口盘点:对照 xvisor 与 bao

> **这是什么：** 把当前 ARM64 实现和 `../xvisor`、
> `../bao-hypervisor`（本机仓库上一级目录下的参考源码树，不在本仓库内）逐项对照后，
> 列出还缺哪些功能、各自排在哪个里程碑。**决定本身**（为什么这样排序）在
> [ADR-0017](../../adr/0017-el2-hardening-before-scheduler-and-passthrough-milestone.md)，
> 本文只补证据、对照和覆盖情况。
>
> **目标有两个，缺一不可：** 学透 EL2 核心技术，同时要能在 RK3588 上跑业务。
>
> **方法与可信度：**
> - 本仓库一侧的缺口，是在 `hypervisor/arch/` 下用 grep 核实的（证据见下表）。
> - xvisor、bao 一侧**只看了目录结构和文件名**，没有逐文件读实现；表里点名的文件是
>   “去哪里读”的入口，不是对其实现的结论。
> - 盘点日期 2026-10-20；本文随实现演进更新，不带日期。

## 1. 缺口总表

“已排”一栏对应 ADR-0017 和 [Linear 路线图](https://linear.app/jamestam/project/hyper-4cbc13150332)。

| # | 缺口 | 本仓库现状（已核实） | 为什么要紧 | 参考入口 | 已排 |
|---|---|---|---|---|---|
| 1 | **EL2 自己没开 Stage-1 MMU 和 cache** | `arch/` 下没有对 `SCTLR_EL2`、`TTBR0_EL2` 的写入 | hypervisor 内存是 Device 类型。自旋锁的 `ldxr/stxr` 在 QEMU 上能跑，**真机上不保证可靠**；`-mstrict-align` 也因此必须；性能差 | xvisor：`arch/arm/cpu/common/mmu_lpae.c`、`arch/arm/cpu/arm64/cpu_proc.S`；bao：`src/core/mem.c`、`src/arch/armv8/armv8-a/pagetables.S` | M11 前置 A |
| 2 | **`HCR_EL2` 没有陷入敏感操作** | 只设 `VM/FMO/IMO/AMO/RW`（`guest/vm.c`）；`vmexit.c` 里对 SMC 没有处理 | 没设 `TSC`，真机上 guest 的 `smc` **直达 EL3**（TF-A），可绕过 PSCI 仿真；`TWI/TWE`、ID 寄存器、PMU/debug（`MDCR_EL2`）也没管 | xvisor：`cpu_vcpu_helper.c` 里 `HCR_TSW/TSC/TWE/TWI` 的设置、`cpu_vcpu_sysregs.c`、`cpu_vcpu_coproc.c` | M11 前置 A |
| 3 | **没有 TLB 和 cache 维护** | 全仓库没有一条 `tlbi`、`dc`、`ic` | 静态页表碰巧能跑；M11 在同一个核上切换 VM、以及任何 Stage-2 改动，都需要 `tlbi` 和 VMID 管理 | xvisor：`cpu_inline_asm.h`；bao：`src/arch/armv8/armv8-a/inc/arch/tlb.h` | M11（TLB 与 VMID）；**guest cache 维护未排**，见 §3 |
| 4 | **PSCI 只实现 6 个函数** | `VERSION`、`CPU_ON`、`CPU_OFF`、`SYSTEM_OFF`、`SYSTEM_RESET`、`FEATURES`（`arch/psci.h`） | 缺 `CPU_SUSPEND`、`AFFINITY_INFO`、`MIGRATE_INFO_TYPE`、`SYSTEM_RESET2` 和 SMCCC 版本/特性探测；Linux 6.x 会探测 | xvisor：`arch/arm/cpu/common/emulate_psci.c`；bao：`src/arch/armv8/psci.c`、`armv8-a/psci.c` | M11 前置 B |
| 5 | **Stage-2 是静态的，hypervisor 没有分配器** | 1 GB 块加一个 2 MB 的洞（`mmu/stage2.c`）；无 `malloc`/页分配器 | 动态创建销毁 VM、共享内存、设备 MMIO 映射都需要 4 KB 粒度、`map/unmap`、权限控制 | xvisor：`core/vmm_guest_aspace.c`、`core/vmm_host_ram.c`；bao：`src/core/mem.c`、`armv8-a/page_table.c` | M12 前置切片 |
| 6 | **物理中断和 MMIO 直通** | 只有 vuart 的软件 SPI 注入 | 业务要用网卡和存储：物理 SPI 要路由给 guest、处理 EOI/deactivate，设备 MMIO 要映射进 guest | xvisor：`arch/arm/cpu/common/vgic_v3.c`、`core/vmm_host_irq.c`；bao：`src/arch/armv8/vgicv3.c` | M16 |
| 7 | **SMMU（DMA 隔离）** | 无 | 直通设备做 DMA 会绕过 Stage-2，没有它就没有隔离 | xvisor：`drivers/iommu/`（含 `arm-smmu-regs.h`）、`core/vmm_iommu.c`；bao：`armv8-a/smmuv2.c`、`iommu.c` | M16 |
| 8 | **vGIC 完备性** | LR 数量固定为 4（`ich_lr[4]`），未按 `ICH_VTR_EL2` 探测；无 maintenance 中断；无 ITS/LPI | PCIe MSI、virtio-pci 需要 ITS/LPI；LR 数量随实现而变 | xvisor：`vgic_v3.c`；bao：`vgicv3.c`、`gicv3.c` | LR 探测在 M11；maintenance 与 ITS/LPI 在 M16 |
| 9 | **ID 寄存器过滤** | 无 | 决定 guest 能看到 PAuth、MTE、SVE、PMU 哪些特性，必须和实际保存/恢复的状态一致 | xvisor：`cpu_vcpu_sysregs.c`、`cpu_vcpu_ptrauth.c`、`cpu_vcpu_vfp.c` | 过滤在 M11 前置 A；与保存状态的对齐在 HV-009 完成（2026-12-03：EL2 不切换的特性一律报告为未实现，[spec](../../superpowers/specs/2026-12-03-hv009-trap-reduction-design.md)） |

## 2. 缺口落在哪个里程碑

```mermaid
flowchart LR
    G1["1 EL2 Stage-1 MMU 与 cache"] --> PA["M11 前置 A<br/>EL2 加固"]
    G2["2 HCR_EL2 陷入集合"] --> PA
    G9a["9 ID 寄存器过滤"] --> PA
    G4["4 PSCI 与 SMCCC 补全"] --> PB["M11 前置 B"]
    G3a["3 TLB 与 VMID"] --> M11["M11 调度器"]
    G8a["8 LR 数量探测"] --> M11
    G5["5 动态 Stage-2 与分配器"] --> M12["M12 前置切片"]
    G6["6 物理中断与 MMIO 直通"] --> M16["M16 直通与隔离"]
    G7["7 SMMU"] --> M16
    G8b["8 maintenance 中断与 ITS/LPI"] --> M16
    G3b["3 guest cache 维护"] -.未排期.-> K["已知缺口"]
    G9b["9 过滤与保存状态对齐"] -.未排期.-> K
```

实线表示已经排进计划，虚线表示没有排期，记为已知缺口（见 §3）。路线图本身（顺序、各阶段的
验收目标、否决的方案）见 ADR-0017，这里不重复。

## 3. 未排期或只部分覆盖的项：记为已知缺口

下面五项（2026-12-26 补一项）没有排进任何里程碑，或者只覆盖了一部分。按 `CLAUDE.md` 的
“里程碑前置：限时与范围锁”：前置阶段的范围在开工前锁定，**过程中新发现的缺口记成已知缺口，
不追加进当前前置阶段**；前置 A 的时间盒是 2 周、前置 B 是 1 周，到期未完成的部分也转为已知缺口。

| 项 | 说明 | 何时再评估 |
|---|---|---|
| guest cache 维护 | set/way 操作的陷入（`HCR_EL2.TSW`）、指令 cache 一致性。xvisor 在 `cpu_vcpu_helper.c` 里设了 `TSW` | M11 之后。2026-12-26 补：EL2 以 Normal-WB 读写 guest RAM，在没有 FEAT_S2FWB 的核（RK3588）上遇到关着缓存写内存的 guest 会读到旧数据。ISV=0 解码的取指**已修**（读之前 `dc civac`）。仍是缺口：~~vITS `its_mem` 不遵守 GITS_CBASER/BASER 和 GICR_PROPBASER 的 cacheability（另一片处理）~~（同日补：已处理，四个表寄存器读回 EL2 实际用的属性，见 [vITS 表属性](../../superpowers/specs/2026-12-26-arm-vits-table-attributes.md)）；io_req 页（只在 Service VM 的 stage-2 里）的属性没有写进 ABI（[EL2 入口随机测试](../../superpowers/specs/2026-12-26-arm-guest-entry-fuzz.md)） |
| DM 对不可信 guest 输入 | 2026-12-26 补：virtio-mmio 的 7 个后端和两个 RTC 已有随机测试（[spec](../../superpowers/specs/2026-12-26-dm-guest-input-fuzz.md)）。仍是缺口：~~USB 直通的同步控制传输（最多约 34 分钟）~~（同日补：已异步，见 [spec](../../superpowers/specs/2026-12-26-dm-usb-control-async.md)；剩每轮至多一次 5 s 的 `SET_INTERFACE` / `CLEAR_HALT`）、~~慢速 i2c 总线、卡住的 blk 后端文件~~都会阻塞主循环（同日补：i2c 与 blk 已不阻塞，见 [spec](../../superpowers/specs/2026-12-26-dm-loop-stall.md)；剩 gpio 约 1 s 的 ioctl 和 usb_pt 有上限的同步调用）；~~ivshmem BAR2 地址未裁剪就交给 HSM~~（同日补：每一层都会拒绝，见 [HSM 映射记账](../../superpowers/specs/2026-12-26-hsm-map-bookkeeping.md)；该片的缺口是 hypervisor 不校验声明的 MMIO 窗口）；~~virtio-pci、vhost、xHCI/USB、ivshmem、PCI 核心没有随机覆盖~~（同日补：除 vhost 外已覆盖，见 [spec](../../superpowers/specs/2026-12-26-dm-pci-input-fuzz.md)）；~~VM 重启后直通的 function 不做 FLR~~（同日补：静默时已做 FLR，见 [spec](../../superpowers/specs/2026-12-26-pt-device-reset-on-reboot.md)；没有任何复位能力的 function 仍只静默，作为接受的风险照常可分配）；同日补：guest 的 USB 端口复位不到达借出设备的缺口已关（见 [spec](../../superpowers/specs/2026-12-26-dm-usb-port-reset.md)），新增的阻塞是设备不应答时一次复位约一分钟 | 另开一片 |
| SError 与 RAS | 真机上会遇到，QEMU 里几乎不触发 | M15 上板前 |
| Spectre 类缓解 | 如 `SMCCC_ARCH_WORKAROUND`。前置 B 的 SMCCC 探测会涉及，但没写成交付物 | M15 上板前。2026-12-26 补：**已完成**本板所需的部分：A76 的 guest 退出先跑分支历史循环；对 guest 的 WORKAROUND 回答不变，本板 guest 不查询（[Spectre-BHB 一片](../../superpowers/specs/2026-12-26-arm-spectre-bhb.md)） |
| hypervisor 栈保护页 | 开了 Stage-1 之后才有实现基础，但没有排进具体阶段 | **已完成**（[栈保护页一片](../../superpowers/specs/2026-12-13-arm-el2-stack-guard.md)，2026-12-13） |
| ID 过滤与保存状态对齐 | 前置 A 过滤后暴露的特性，M11 的上下文切换是否都保存了，需要在两份 spec 里对齐 | **已完成**（HV-009，2026-12-03）：PMU、SPE、TRBE、trace、BRBE、SVE、SME、MTE、AMU、MPAM、PAuth 报告为未实现，约束的是遵守 ID 寄存器的 guest；对不遵守的 guest，trace / AMU / SPE / TRBE / MPAM / RAS 寄存器的陷入还没开，随真机（XL-007、HV-038）。2026-12-28 补：不遵守的 guest 执行 PACGA、LS64、SVE、SME、MRRS 等指令现在得到 UNDEF，不再停掉 vCPU。ID 过滤改为白名单，FPMR、D128、NMI 等 EL2 不支持的字段都读 0，见 [spec](../../superpowers/specs/2026-12-28-id-hidden-features.md)；其中写了哪些核有 SPE、TraceFilt。这两者的寄存器现在也陷入，得到 UNDEF，见 [spec](../../superpowers/specs/2026-12-28-arm-debug-trace-gaps.md) |

> **更正：** 此前我曾提议把其中三类作为前置 A 的可选切片写进 spec。前置 A 已定 2 周时间盒且范围
> 锁定，所以这里改为已知缺口，不并入前置 A。

## 4. 选做项（不挡路）

对学习有价值，但不在“学透 EL2 加跑业务”的主线上，放在 M16 之后：

- **bao：** 缓存着色（`src/core/cache.c`、`mem.c`，隔离 LLC）、静态 IPC 与共享内存通道
  （`src/core/ipc.c`、`shmem.c`）、实时性。
- **xvisor：** 可插拔的设备仿真框架（`core/vmm_devemu.c`）、多种调度算法（`core/schedalgo/`）、
  负载均衡（`core/loadbal/`）。
- SVE、MTE 的暴露。

## 5. 验证边界

- 前置 A 里“真机上 `ldxr/stxr` 在 Normal 内存上更可靠”，**QEMU 里验证不了**：QEMU 本来就不会在
  Device 内存上让它出错。在 QEMU 里只能验证“开了 MMU 与 cache 之后不崩、现有测试仍全部通过”。
  按仓库规则这部分标成**静态验证**，留到 M15 上板确认。
- `TSC` 陷入可以用 SVM 用例在 QEMU 里验证：guest 执行 `smc`，hypervisor 拦截并返回
  `NOT_SUPPORTED`。
- M16 的验收（直通设备稳定运行）只能在真机上做。
- 2026-12-26 补：IRQLINE / INJECT_MSI、直通中断、限流的延迟投递与 reset / destroy 的竞态只在 host 测试里复现与验证（`race_hook` 单线程模拟另一个 pCPU），QEMU 与 RK3588 上没有复现。~~vUART 的脉冲不经 `irq_shut`。~~（2026-12-26 补：vUART 与看门狗的脉冲已经过 `irq_shut`；~~`vwdt_fire` 的复位分支在拆除中途仍可能置 `stopping`~~，见 [spec](../../superpowers/specs/2026-12-26-irq-state-gaps.md)（同日补：已修，见 [spec](../../superpowers/specs/2026-12-26-guest-stop-race.md)）。）Service VM 侧仍开着的低危项（S1–S6）见 [hypercall 随机测试](../../superpowers/specs/2026-12-26-hypercall-fuzz.md)。
- 2026-12-26 补：VM 被别的进程销毁后，旧 DM 不再占着电源事件注册（[spec](../../superpowers/specs/2026-12-26-vm-event-after-destroy.md)）。仍开着：别的进程 RESET 实时 VM 时旧 DM 收不到事件；~~板上 fuzz 之后剩 8 页 pin 没有解释~~。（2026-12-28 补：RESET 仍不通知，但 DM 停止时会收干净；那 8 页很可能是计数滞后，板上未验证；同时修了旧 DM 启动或销毁别人 VM 的缺陷，见 [spec](../../superpowers/specs/2026-12-28-dm-foreign-lifecycle.md)。）
- 2026-12-26 补：整个 vGIC（distributor、LR、SGI、放置）有了 host 随机测试，对照参考模型逐步检查；不含 vITS / LPI 和真实并发，x86 没有对应的测试（[vGIC 随机测试](../../superpowers/specs/2026-12-26-vgic-fuzz.md)）。
- 2026-12-26 补：vGIC 与 VM 拆除有了每 pCPU 一个线程的 ThreadSanitizer 测试（[spec](../../superpowers/specs/2026-12-26-host-race-test.md)），修了 5 处跨 CPU 竞争。仍不覆盖：arm64 弱内存序与汇编、HW 链接的线与电平线、LPI、PMU、~~`gic_spi_disable` 等 RWP 没有上限~~（2026-12-28 补：已加 10 s 上限，见 [spec](../../superpowers/specs/2026-12-28-bounded-hw-waits.md)）、hypercall 注入与 Stage-2 的并发，x86 没有对应的测试。
- 2026-12-26 补：Service VM 的并发 hypercall、VM 复位与销毁和 vGIC 并发也有了 TSan 测试，修了 4 处锁下写、锁外读（[spec](../../superpowers/specs/2026-12-26-host-race-hypercalls.md)）。仍开着：`hv_shell`、调度转储与 `restart_pending` 的锁外普通读，`stage2_region_op` 在锁外查根，真正的 `stage2.c`、vITS / LPI、静态 VM 重启不在测试里，锁序检查不在仓库里。
- 2026-12-26 补：OP-TEE 中介层有了 host 随机测试（顺序与 TSan 两版），对着假 OP-TEE 检查每个交出去的地址；真 OP-TEE 仍只在 D 的 `optee-check` 里跑。同时修了 MEM_REGION 不保护静态 OP-TEE 客户端的缺陷（[spec](../../superpowers/specs/2026-12-26-optee-med-fuzz.md)）。
- 2026-12-26 补：guest 可达、但没有随机测试的代码，按风险排序（普查，基线 381ac707）：`optee_med.c`（已做）> `pt_pci.c` + `pci_vdev.c`（配置写透传到硬件，PF 与借走的 VF 跨 VM 共享状态，只有 QEMU 的 pfuzz）> `vmexit.c` / `data_abort.c`（分派层，gfuzz 已覆盖编码）> `guest/vm.c` > `stage2.c`、`smmuv3.c`、`gic_its.c`（只能间接到达）。~~下一个候选是两个 VM 的 ECAM 随机测试。~~（2026-12-27 补：已做，见[PCI 配置空间随机测试](../../superpowers/specs/2026-12-27-pci-config-fuzz.md)。）
- 2026-12-27 补：直通 PCI 的配置空间有了双 VM 随机测试，修了 4 处缺陷：关了解码的功能收回时留下未屏蔽的向量、MSI 与 MSI-X 向量 0 共用绑定、guest 复位后影子与绑定不清（这三处只伤持有者自己），以及功能不应答内存时照样访问它的 MSI-X 表。仍开着：没有多线程版本，`d3hot_delay` 为 0 的设备，真实设备上的 AF FLR、MSI 恢复和 Immediate Readiness，`pci_vdev_bar_hit` 不在随机测试里，PF 复位后幽灵 VF 的视图。
- 2026-12-26 补：`hsm.ko` 的用户态接口有了随机测试，只在 arm64 的 QEMU 上跑（门禁内核与 KASAN / lockdep debug 内核）；x86 没有 fuzz，WAIT / COMPLETE 只由定向用例覆盖。仍开着的低危项（L2 的剩余部分、L4–L6）见 [HSM 随机测试](../../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)。

## 6. 相关文档

- [ADR-0016](../../adr/0016-acrn-model-roadmap-decisions.md)、
  [ADR-0017](../../adr/0017-el2-hardening-before-scheduler-and-passthrough-milestone.md) — 路线图排序与修订
- [current-architecture.md](current-architecture.md) — 当前实现，§8 有已知缺陷
- [target-architecture.md](target-architecture.md) — 终点形态（ACRN 模型）
