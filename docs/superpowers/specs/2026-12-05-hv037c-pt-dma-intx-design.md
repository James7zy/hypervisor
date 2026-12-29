# DM 拉起的 VM 的直通 DMA 与 INTx 设计

日期：2026-12-05。范围：DM 用 `--pt` 交给 post-launched VM（VM2）的 PCI 功能能对 VM2 自己的 RAM 做 DMA、DMA 不到别处，
INTx 送进 VM2；SMMUv3、AMD-Vi、VT-d 三个后端都走 `common/mm/iommu.c`。不做：MSI、虚拟 BDF、可重定位 BAR。

前置：[ADR-0043](../../adr/0043-arch-iommu-dma-isolation.md)（requester 表在 common，arch 钩子 present / map / unmap_all /
attach / detach）、[ADR-0038](../../adr/0038-dm-launched-vm-ram-from-service-vm.md)（VM2 的 RAM 由 Service VM 按页给，`HC_VM_MEM_REGION`）、
[x86 运行期 PCI 直通](2026-12-04-hv037-rt-pci-cfg-design.md)（D4：DM 拉起的 VM 的功能只记归属，DMA 挡住，`shortcut:`）、
[ARM PCI 直通](2026-12-05-hv037-arm-pci-linux-design.md)（D6–D8：VM2 的 `pcie` 节点没有 INTx / MSI）。

## 1. 问题

1. **DMA**：post-launched VM 的 RAM 不是一段连续 HPA，而是 HSM 在 `SET_MEMSEG` 里逐段 pin 住的 4 KB 匿名页，
   每段 Service-VM 物理连续的页一个 `HC_VM_MEM_REGION`。`iommu_assign` 以前只认静态 VM 的 `ram_pa + mem_size`，
   于是 DM 拉起的 VM 的域留空（D4），设备的 DMA 全被挡住。
2. **页的回收**：VM2 销毁、`UNSET_MEMSEG` 之后这些页回到 Service VM，可能马上给别的 VM。域里留着它们，设备就能写别人的内存。
3. **INTx**：DM 只做了 `HC_DEV_ASSIGN`，没有人把功能的物理 INTx 绑到 VM2 的中断线上；ARM 的 VM2 树里也没有 `interrupt-map`。

## 2. 决策

### D1 域跟着 Stage-2 走（common，`iommu.c`）

- `iommu_assign`：post-launched VM 的第一个设备 attach 前，按 RAM 窗口 `[mem_base, mem_base + mem_size)` 走一遍第二阶段页表
  （`vm_arch_gpa2hpa`），把 HPA 连续的每一段 `iommu_arch_map` 进域。DM 的顺序是先 `vm_setup_memory` 再 `vm_assign_device`
  （与 ACRN 相同），所以 gate 走的是这条路径。窗口里还没有 RAM 时域是空的，attach 照常。
- `HC_VM_MEM_REGION` 成功后调用 `iommu_vm_map` / `iommu_vm_unmap`（`hypercall.c`，在 hypercall 返回之前）：
  MAP 在整段都进了 Stage-2 之后跟进；UNMAP 在 Stage-2 撤掉之后、返回 Service VM 之前从域里撤并失效 IOTLB。
  VM 当时没有接上的设备时什么也不做（attach 时的遍历会补上）；只对 post-launched VM 生效，范围裁到 RAM 窗口。
- 销毁：`vm_destroy` 里 `iommu_vm_release` 在 hypercall 返回前 detach 再 `unmap_all`（不变）；HSM 只在 hypercall 返回后
  才放 pin（ADR-0038），所以页回到 Service VM 时域里已经没有它们。
- 跟不上时降级：域的 map / unmap 失败（表页池用完、要拆块）时 `block_all`：VM 的设备全部 detach（被挡住），域清空，
  归属保留，打一行 `[hv] IOMMU: VM%u: domain cannot follow its RAM, its devices are blocked`。不让 MEM_REGION 失败：
  Stage-2 已经变了，回滚它比挡住设备更难，而且"设备挡住"是安全的那一边。表里用 `attached = false` 记被挡住的槽，
  release / destroy 照常收回。
- 新的 arch 钩子 `iommu_arch_unmap(m, gpa, len)`：整页对齐且全部已映射；不能拆块，失败返回 -1。
  `iommu_arch_map` 增加约定：设备可能已经接上，后端负责失效它缓存的东西。`iommu_arch_attach` 在域还没有表时建一个空的。

### D2 三个后端

| 后端 | map（已接上时） | unmap | 表页池 |
|---|---|---|---|
| SMMUv3 | `s2_map` 后按 flush 发 `CMD_TLBI_S12_VMALL` + `CMD_SYNC` | `s2_unmap` + 同上 | `linux_smmu` 80 页（CPU 侧 192，镜像仍在 EL2 2 MB 内） |
| AMD-Vi | `amdvi_pt_map` 后 `INVALIDATE_IOMMU_PAGES`（QEMU 的 NpCache） | 新 `amdvi_pt_unmap`：只清整叶，不拆 2 MB 块（2026-12-28 补：变空的表也还给池，见[参考映射测试](2026-12-28-stage2-model.md)的 D1） | 默认 96 页 |
| VT-d | `flush` 后全局 IOTLB 失效（caching mode） | `npt_unmap(&vtd_fmt)` + flush + 失效 | 默认 96 页 |

VM2 的 128 MB 全是分散的 4 KB 页时一个域约 66 页表（64 个叶表加上层），所以池按这个定。

### D3 INTx 的来源：板级固定连线（DM）

DM 不能读物理 INTx：x86 的 Service VM 是 `pci=off`、DSDT 是 hypervisor 造的，ARM 的 Service VM 没有 `pcie` 节点；hypervisor 也
没有 AML 解释器。可用的最小正确来源是板级芯片组的固定连线，与静态 profile 的 `BOARD_SVM2_PT` host GSI 20 同一来源：

- q35：总线 0 槽 s（< 25）的引脚 p → PIRQ (s + p) % 4 + 4 → I/O APIC GSI 20 + (s + p) % 4（QEMU `lpc_ich9.c`）。
  `board.h` 的 `BOARD_PCI_INTX_GSI(s, p)`，DM 的 `HOST_PCI_INTX_GSI` / `HOST_PCI_INTX_SLOTS`，`x86_guest_layout_test` 逐槽比对。
- QEMU virt：引脚 p 槽 s → INTID 35 + (s + p) % 4，电平（`virt.c create_pcie_irq_map`）。`board.h` 的 `BOARD_PCIE_INTX_SPI`，
  DM 的 `GUEST_PCI_SPI` 恰好是同一个 swizzle，`stage2_build_test` 比对，所以 ARM 上 host SPI = guest SPI。

`guest_pt_intx(bdf, &host, &virq)`（DM 的 arch 钩子，`devicemodel/arch/*/launch.c`）给出主机中断与 guest 线：x86 host GSI
20 + s % 4、guest GSI 16 + s % 4（VM2 的 `_PRT`），edu 0:6.0 → 22 → 18；arm64 两边都是 INTID 37（00:02.0）。
`launch_create` 在 assign 之后、START 之前调 `vm_set_ptdev_intr`（新 vmmapi 包装，现成的 `HV_HSM_IOCTL_SET_PTDEV_INTR`，
电平）；失败则销毁 VM。销毁时 `ptdev_release_vm` 解绑（不变）。只对 ≤ 0xFFFF 的 id（PCI BDF）做；arm64 平台设备的线
仍由调用者给。

`shortcut:` 只假设 INTA：Service VM 读不到功能的 Interrupt Pin（配置空间是 hypervisor 的）；直通的功能用 INTB–INTD 时，
让 `HC_DEV_ASSIGN` 带回引脚。板级连线只覆盖 q35 / QEMU virt；RK3588 等新板要在 `board.h` 给出自己的连线。

### D4 ARM 的 VM2 树

实时 VM 带 `--pt` 时 `pcie@3f000000` 节点加 `#interrupt-cells`、`interrupt-map-mask`、`interrupt-map`（与非实时 VM2 同一张表），
仍然没有 `msi-map`。`guest_fdt_test` 断言 00:02.0 的 INTA 是 SPI 5。

## 3. 模式检查（GoF）

- **复用 Bridge**：`iommu_arch_*` 钩子已经把 common 的归属 / 生命周期与三家表格式分开，本切片只加一个 `unmap` 钩子，
  不另造抽象。
- **复用 Template Method 的形状**：`iommu_assign` 的"先 map 后 attach、失败回滚"顺序不变，只把"map 什么"换成按 VM 类型的两步。
- **Iterator（内联）**：`next_run` 逐段给出 HPA 连续的 run，没有单独的迭代器对象。
- **复用 Observer 的位置而不引入 Observer**：MEM_REGION 直接调 `iommu_vm_map/unmap` 两个函数，没有注册表；只有一个订阅者。
- **放弃 Strategy**（静态 / post-launched 两种填域策略做函数指针）：两个分支，一个 `?:` 就够。
- **放弃共享页池**：SMMU 与 CPU Stage-2 共用池要跨两把锁，改为拆分 `linux_smmu` 的两个池。
- **放弃用 `vm_memmap` 记录**：它上限 64 段且没接进 `struct vm`，分散的 4 KB 页放不下；直接走第二阶段页表。
- **放弃改 ABI**（`HC_DEV_ASSIGN` 回传主机中断号）：要改 hypercall 与 HSM uapi，会与并行的 MSI 切片冲突；板级连线够用。

## 4. 与参考实现的差异

- **ACRN VT-d**：`vtd.c` 用 VM 的 EPT 直接当二级页表，post-launched VM 的域天然跟着 EPT 走，不需要镜像。本工程各后端各自建表
  （ADR-0043：AMD-Vi v1 表与 NPT 格式不同，SMMU 表有自己的池），所以要在 MEM_REGION 上镜像；代价是一份页表的内存和一次失效。
- **ACRN 中断**：DM 从 Service VM 的 sysfs / 配置空间读物理 INTx 引脚与 IOAPIC 线（`passthru.c` 的 `pciaccess`），再用
  `vm_set_ptdev_intx_info` 告诉 hypervisor（`ptirq_add_intx_remapping`）。本工程的 Service VM 看不到这台设备的任何东西
  （配置空间与 ACPI 都是 hypervisor 的），所以改由板级常量给出，复用已有的 `SET_PTDEV_INTR`（ACRN 的同一位置）。
- **Xvisor / bao**：都只有静态分区，没有 post-launched VM 的按页 RAM，SMMU 域在建 VM 时一次填好。

## 5. 时序

```mermaid
sequenceDiagram
    participant DM as hyper-dm（Service VM）
    participant HSM as hsm.ko
    participant HC as hypercall.c
    participant IO as common/mm/iommu.c
    participant AR as iommu_arch_*（SMMUv3 / AMD-Vi / VT-d）
    DM->>HSM: SET_MEMSEG（按页 pin）
    HSM->>HC: HC_VM_MEM_REGION MAP（每段一次）
    HC->>HC: vm_arch_mem_region 逐页进 Stage-2
    HC->>IO: iommu_vm_map(vm2, ipa, len)
    IO-->>HC: 还没有接上的设备：不做
    DM->>HSM: ASSIGN_DEVICE(bdf)
    HSM->>HC: HC_DEV_ASSIGN
    HC->>IO: iommu_assign(vm2, bdf)
    IO->>IO: mirror：next_run 走 Stage-2 窗口
    IO->>AR: iommu_arch_map（每个 HPA 连续段）
    IO->>AR: iommu_arch_attach(vm2, bdf)
    DM->>HSM: SET_PTDEV_INTR(host, virq, LEVEL)
    HSM->>HC: HC_SET_PTDEV_INTR → ptdev 绑定
    Note over DM,AR: VM2 运行，edu DMA 进自己的 RAM，INTx 进 VM2
    DM->>HSM: VM_DESTROY
    HSM->>HC: HC_DESTROY_VM
    HC->>IO: iommu_vm_release：detach 后 unmap_all（失效）
    HC-->>HSM: 返回
    HSM->>HSM: 放 pin（页回到 Service VM，已不在任何域里）
```

## 6. 类图

```mermaid
classDiagram
    class iommu_c {
        table[IOMMU_DEV_MAX] vm, dev, attached
        iommu_assign(m, dev)
        iommu_vm_map(m, gpa, len)
        iommu_vm_unmap(m, gpa, len)
        iommu_release(m, dev)
        iommu_vm_release(m)
        -mirror(m, gpa, end)
        -block_all(m)
    }
    class iommu_arch {
        <<hooks>>
        iommu_arch_map(m, gpa, pa, len)
        iommu_arch_unmap(m, gpa, len)
        iommu_arch_unmap_all(m)
        iommu_arch_attach(m, dev)
        iommu_arch_detach(dev)
    }
    class smmuv3_c
    class amd_iommu_c
    class vtd_c
    class hypercall_c {
        mem_region_locked()
    }
    class dm_launch {
        launch_create()
        guest_pt_intx(bdf, host, virq)
        vm_set_ptdev_intr()
    }
    hypercall_c --> iommu_c : MEM_REGION 之后
    iommu_c --> iommu_arch
    iommu_arch <|.. smmuv3_c
    iommu_arch <|.. amd_iommu_c
    iommu_arch <|.. vtd_c
    dm_launch ..> hypercall_c : HSM ioctl
```

## 7. 锁

`vm_lc_lock`（MEM_REGION、assign、destroy 都持目标的）→ `iommu_lock` → arch 的 Stage-2 锁（`vm_arch_gpa2hpa` 里，叶子锁）。
钩子仍在 `iommu_lock` 下运行；`iommu_fault` 不变（中断上下文，不持锁）。

## 8. 验证

- host：`iommu_test`（attach 时镜像的分段、窗口裁剪、静态 VM 不受 MEM_REGION 影响、map / unmap 失败降级、降级后的 release）、
  `amdvi_test`（`amdvi_pt_unmap`：整叶清、半块拒绝、空洞跳过、非法参数）、`hypercall_test`（MAP 成功后整段一次、
  UNMAP 成功后一次、失败 / 回滚 / PROTECT 都不调）、`vmmapi_test`（`launch_create` 绑 INTx、失败即销毁、平台设备不绑）、
  `dm_x86_load_test`（`guest_pt_intx`）、`guest_fdt_test`（实时树的 `interrupt-map`）、`x86_guest_layout_test` /
  `stage2_build_test`（DM 的连线与 board 的相同）。
- QEMU：`make test-x86-dm`（SVM 与 `X86=vmx`）和 `make test-linux` 里 VM2 加载 `edu_dma.ko`（`guest/edu_dma/`）：
  模式经 edu 拷回一致（DMA 进自己的 RAM）；读 Service VM 内核（x86 `0x41000000`，ARM `0x80080000`）得全零，SMMUv3 与 VT-d
  上 hypervisor 还打出 `DMA blocked … read`（QEMU 的 AMD-Vi 遇到空表项只拦截、不记事件，ADR-0043，所以 SVM 只看全零）；4 次传输 4 次中断，`/proc/interrupts` 的行在预期的 IO-APIC 引脚 / GIC INTID 上；DM 日志有 INTx 绑定行。
- 新镜像：两份 initramfs 的拷贝加 `edu_dma.ko` 与新的 `hyper-dm`，`tests/*-gate.sha256` 第 2 行重新钉住。

### 结果（2026-12-05）

- `make test-x86-dm`：SVM `edu DMA through its RAM ok, 0x41000000 blocked, 4 INTx on host GSI 22 -> GSI 18`；
  `X86=vmx` 同上并有 `(VT-d fault)`。`make test-linux`：`edu DMA through its RAM ok, 0x80080000 blocked (SMMU fault), 4 INTx on INTID 37`。
- 回归：`make host-test`、`make test`、`make test-x86`（含 `X86=vmx`）、`make test-x86-linux`（含 `X86=vmx`）全过；rebase 到含 x86 S5 的 develop 后 x86 的门禁（`test-x86` 两个后端、`test-x86-linux` SVM、`test-x86-dm` 两个后端）重跑全过。
- 变异（各施加一次、确认失败、复原）：attach 时不遍历 → gate `own RAM copy BAD`；DM 不绑 INTx → `0 interrupts`、行计数 0；
  gate 的 outside 换成 VM2 自己的 GPA → `READ 49 89 f7 …`；host 侧：MEM_REGION 不镜像 map / unmap、`block_all` 不 detach、
  静态 VM 也镜像、run 不查 HPA 连续、`amdvi_pt_unmap` 拆半块、hypercall 不调 `iommu_vm_map/unmap`、`guest_pt_intx` 槽算错、
  实时树没有 `interrupt-map`、board 连线改掉，各自让对应 host 测试失败。
- 观察：SMMU 对被挡住的读按 4 字节各记一个 event，`iommu_fault` 前 8 次之后就节流，所以一次 4 KB 的越界读只打 8 行。

## 9. ACRN C 编码规范例外

- **C-CU-02（单一 return）**：`amdvi_pt_unmap`、`guest_pt_intx`、`iommu_vm_map/unmap` 用早返回检查参数，与所在文件
  （`amdvi_tbl.c` 的 `amdvi_pt_map`、`iommu.c` 的 `iommu_assign`）的既有写法一致；改成单出口要多一层嵌套，读起来更难。
- 其余新代码按规范写：循环体都带花括号（C-ST-02），循环计数不在体内改（C-ST-07，`amdvi_pt_unmap` 因此用 `while`），
  一行一个赋值（C-CU-01）。`if` 单语句不加花括号沿用文件风格，规范没有对应条目。

## 10. 已知缺口

- 只假设 INTA（D3 `shortcut:`）；只有 q35 与 QEMU virt 的连线；多个功能共享一条主机 INTx 线时第二个绑定被 `irq_owner` 拒绝（DM 报错并销毁 VM），未在 gate 上验证。
- `HC_MEM_OP_PROTECT` 不镜像：域里仍是读写（`shortcut:`，hypercall.c）。今天的 DM 不对直通 VM 用 PROTECT。
  2026-12-28 补：MAP 时的只读和内存类型同样不进域（[参考映射测试](2026-12-28-stage2-model.md)的已知缺口 1）。
  同日再补：不再靠“今天不用”。有直通设备的 VM，RAM 上没有 W 的 MAP、PROTECT 回 EBUSY（[spec](2026-12-28-dma-permissions.md)），`shortcut:` 已删。
- AMD-Vi 的 `amdvi_pt_unmap` 不拆 2 MB 叶：DM 拉起的 VM 的 RAM 都是 4 KB 页，静态 VM 不走 unmap。
- 表页池按 128 MB 的 VM2 定；更大的 RAM 窗口要加池（或把池移出镜像），否则走降级路径（设备被挡住，有日志）。
- 只在 QEMU 上验证；真实硬件上的 IOTLB 失效时序、ATS 未覆盖。
