# HV-037/ARM：Linux gate 开 SMMUv3，DM 把 PCI 功能直通给实时 VM2

**状态**：实现完成，gate 全绿，变异全部被抓住（见“结果”）；等关卡②（架构师）。
**时间盒**：8 小时（2026-12-05 02:30 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：通用（`common/io/mmio.c` 多一个 `mmio_bus_unregister`；DM `core/main.c` 只改注释）+ ARM（`guest/pt_pci.c`、`pt_mmio.c`、
`vm.c`、`iommu/smmuv3.c` 一行日志；DM 的 `arch/arm64/fdt.c`、`launch.c`、`guest_layout.h`；Makefile 的 `linux_smmu` profile 与 Linux gate 的
QEMU 参数）。x86 行为不变（只多链接一个没人调用的函数）。
**ABI**：不变（1.10）。沿用 HSM-009 的 `HC_DEV_ASSIGN` / `HC_DEV_DEASSIGN`；arm64 上设备 id ≤ `0xFFFF` 解释为 PCI BDF（D2）。
**风险**：R3（隔离：VM 只碰得到分给它的功能的配置空间与 BAR；DMA 由 SMMU 挡住；运行期改 VM 的 MMIO 总线）。

## 目标

上一片（[HV-037/ARM hypervisor 侧 PCI](2026-12-05-hv037-arm-pci-design.md)）只在裸机的 smmu 场景里用过。本片让 arm64 的 Linux gate 也跑在
SMMUv3 + PCIe 上，并让 DM 像 x86（[HV-037/AMD](2026-12-04-hv037-rt-pci-cfg-design.md)）那样把一个 PCI 功能直通给它拉起的实时 VM2：

- `make test-linux` 的 QEMU 加 `iommu=smmuv3,highmem-ecam=off` 与一台 edu（`00:02.0`），hypervisor 用打开 SMMU / PCI 的构建；
  Service VM 看不到这台 edu。
- arm64 的 `vm_arch_dev_assign` 收 PCI 功能（运行期）：检查复用 `pt_check`，`iommu_assign` + BAR 进 Stage-2 + vdev 槽 + 该 VM 的 ECAM 窗口；
  deassign / destroy 收回。
- DM 对 `--rtvm --pt BDF` 调 `HC_DEV_ASSIGN`，并在 VM2 的设备树里给一个 `pci-host-ecam-generic` 节点。

验收（`make test-linux`，连跑 3 次）：VM2 读到功能的配置 ID、读写 BAR；DM 退出后功能仍应答；VM 销毁收回（SMMU 的 detach / unmap 第一次在
gate 里跑）；再 assign 成功；非 Service VM 的 assign 被拒；未分配的 BDF 读全 1。`make test` 与 x86 的 gate（SVM、VMX）不回退。

不做：MSI、DMA 的 `MEM_REGION` 镜像（DM 拉起的 VM 的设备 DMA 一律被挡）、虚拟 BDF、功能的 INTx。

## 现状（读代码核实）

| 项 | 改前 |
|---|---|
| Linux gate 的构建 | `HV_GUEST=linux`，没有 `CONFIG_ARM_SMMUV3`，启动时不扫描 PCI；QEMU 是默认的 `virt`（高端 ECAM，没有 SMMU） |
| 钉住的内核 | `CONFIG_PCI`、`CONFIG_PCI_HOST_GENERIC` 已开（DM-012 要）；`IOMMU_SUPPORT` 没开——guest 不需要：SMMU 是 hypervisor 的 |
| Service VM 的设备树与 Stage-2 | 没有 `pcie` 节点，没有 `dev_win`：ECAM（`0x3f000000`）和 BAR 窗口（`0x10000000` 起）在 VM0 里都没有映射 |
| arm64 的 `vm_arch_dev_assign` | 只收 board 列出的平台设备（`pt_mmio.c`，按 MMIO 基址）；PCI 功能只能静态（`pt_bdf`，`vm_arch_create`） |
| VM 的 ECAM 窗口 | 只给有 `pt_bdf` 的 VM 在启动时注册（`pt_pci_devices_init`）；MMIO 总线只能注册，不能撤 |
| DM 拉起的 VM2 的 ECAM | 非实时：DM 自己的 PCI 总线（DM-012），`0x3f000000` 的访问没人认领 → 转给 DM；实时（DM-013）：设备树没有 `pcie` 节点 |
| `iommu_assign` 对 post-launched VM | 只记归属、不建域、不 attach（HV-037/AMD D4）：DMA 一律被挡 |
| 链接脚本 | 镜像（到栈顶）必须在 `0x40200000` 以下（EL2 用一张 L3 表映射镜像）；`linux` 构建到 `0x401d9c70`，加 SMMU 驱动后超出 `0x3c70` |

## 决定

### D1 Service VM 看不到给出去的功能：不在它的设备树，也不在它的 Stage-2

选“什么都不给”，不选“也给 VM0 陷入 ECAM”。VM0 的设备树没有 `pcie` 节点，Stage-2 里没有 ECAM 也没有 BAR 窗口（没有 `dev_win`），
hypervisor 也不给 VM0 注册 ECAM 窗口：VM0 根本没有 PCI 总线（`/sys/bus/pci/devices` 为空），访问那两段地址和访问任何没映射的 IPA 一样。
给 VM0 一个陷入的 ECAM 只有在 VM0 要拿主机上别的 PCI 设备时才有意义（ACRN 的 Service VM 先拥有全部设备，assign 时再移给 User VM）；
今天 Service VM 不用任何主机 PCI 设备，多一个窗口只是多一处要维护的过滤。gate 在 VM0 里查：没有 `pcie` 节点、没有 PCI 设备。

### D2 设备 id：arm64 上 ≤ `0xFFFF` 是 PCI BDF

HSM-009 D1 的 `hv_hsm_dev.dev` 在 arm64 上是平台设备的 MMIO 基址。PCI 功能沿用同一调用，按值区分：`dev ≤ 0xFFFF` 是段 0 的 BDF
（`bus << 8 | dev << 3 | fn`，与 x86 相同），交给 `pt_pci.c`；更大的是平台设备，照旧走 `pt_mmio.c`。board 列出的平台设备都在 64 KB 以上
（PL061 `0x09030000`；RK3588 的外设在 `0xfd000000` 一带），不会撞。不加 ABI 字段（`flags` 仍 MBZ）：ACRN 分两组 ioctl（PCI / MMIO），
这里一组就够，区分规则写进契约表。

DM 用同一规则：`--pt` 的值 ≤ `0xFFFF` 才给设备树加 PCI 节点。

### D3 hypervisor：`pt_pci_dev_assign`，与静态路径共用 `pt_check` 和 `take`

`pt_pci_vm_assign`（静态，`vm_arch_create`）的循环体拆成两段：`pt_check`（原样）和新的 `take(m, k, p)`（`iommu_assign` → BAR 按 GPA = HPA
进 Stage-2 → 占 `vdevs[m][k]` → `pci_pt_log`）。运行期 `pt_pci_dev_assign(m, bdf)` 用同样两段，前后只多三件事：

1. 错误码映射成 `VM_DEV_*`（与 x86 的 `vm_arch_dev_assign` 一致）：`ENODEV` → ENODEV；`EHYP`（host / ISA 桥、IOMMU）→ EPERM；
   `EOVERLAP`（ECAM 页或 BAR 在某 VM 的 `dev_win` 下）或任何 VM 的静态 `pt_bdf` 点名它 → EBUSY；`EUNSET` / `EPAGE` 或没有 SMMU → EINVAL；
   槽满、SMMU 拒绝（别人持有）、映射失败 → EBUSY。
2. 找一个空槽（静态功能占的槽不动）。
3. 该 VM 的 MMIO 总线上还没有 ECAM 窗口就注册一个（`ecam_access`，16 MB，与静态的相同）。

`take` 失败时自己撤掉做了一半的事（拆 BAR、`iommu_release`）；静态路径原来靠 `vm_arch_create` 的 `undo`，现在两边都撤一次，第二次是空操作。
运行期失败且 VM 一个功能都没剩时把刚注册的窗口撤掉。

`pt_pci_dev_deassign`：只撤运行期给的（静态槽不动），先静默、再拆 BAR、再 `iommu_release`，最后一个功能走时撤窗口——与 x86 的
`vm_arch_dev_deassign` 同一顺序。

**所有 VM 都能收运行期的 PCI 功能**：x86 只收“有静态直通表的静态 VM 或 DM 拉起的 VM”，因为 CF8/CFC 端口只在启动时认领；arm64 的
ECAM 窗口可以运行期注册，没有这个限制。静态 VM 拿到的功能 `iommu_assign` 会建域（它的 RAM）并 attach；DM 拉起的 VM 只记归属（D6）。
gate 用前者让 SMMU 的 attach / detach / unmap 第一次在 gate 里跑。

### D4 ECAM 窗口随功能来去：`mmio_bus_unregister`

DM 拉起的 VM2 是同一个槽：非实时时 `0x3f000000` 是 DM 的 PCI 总线（DM-012，访问不认领 → 转发），实时且带 `--pt` 时是 hypervisor 的陷入窗口。
窗口要是在 VM 销毁后还留在总线上，下一次非实时 VM2 的 PCI 总线就被 hypervisor 的“全 1”盖住。所以：

- `common/io/mmio.c` 新增 `mmio_bus_unregister(m, base)`：按起始地址删一项（与最后一项交换）。调用方保证 VM 的 vCPU 都没在跑
  （分派不加锁）：assign / deassign 只在 CREATED，destroy 时 VM 已停。
- 窗口撤销的三处：运行期 assign 失败后 VM 没功能了、deassign 掉最后一个、`vm_arch_destroy`（`pt_pci_vm_release`）。有静态 `pt_bdf`
  的 VM 的窗口是启动时注册的，永远不撤。
- `vm_arch_destroy` 不清 `vdevs`：通用的 `destroy_locked` 在它之后调 `vm_arch_dev_quiesce`，要用这些槽；下一次 create 的
  `pt_pci_vm_assign` 会清。

`<mmio.h>` 原来说“启动时填好、跨 destroy/create 保留”，注释改为说明这个例外。

### D5 静默：`vm_arch_dev_quiesce` 关功能的命令寄存器

上一片的已知缺口“没有 quiesce”在本片补上（销毁收回要用）：`pt_pci_vm_quiesce` 对 VM 的每个功能写命令寄存器关 I/O / Memory / Bus Master、
开 INTx Disable，清 sizing 状态，打印 `[hv] VMn: PCI b:d.f quiesced`——就是 x86 `quiet()` 的两行。没把它搬进 `common/pci/`：x86 的日志带
`SVM` / `VMX` 前缀（expect 文件依赖），抽成公共函数要么改 x86 的日志，要么多一个前缀参数换两行代码，不值。平台设备照旧什么都不做。

### D6 DMA：DM 拉起的 VM 的功能只记归属，被挡住

沿用 `iommu.c` 的规则（HV-037/AMD D4）：post-launched VM 的功能不建域、不 attach，SMMU 流表项保持 abort（Config 0b000 的 abort
不记事件），不做镜像（下一票）。gate 不验 VM2 的 DMA：被挡时什么也不打印，要判断“没到达”就得知道一次没被挡的写会落到哪个 HPA——
VM2 的 RAM 是 Service VM 一页页给的，GPA ≠ HPA；`iommu_test` 已覆盖“post-launched 不 attach”。

### D7 DM：实时 VM2 的设备树多一个 hypervisor 的 PCI 节点

- `guest_layout.h` 的 `struct guest_dt` 多 `pt_pci`；`launch.c` 的 `guest_load` 在 `pt_dev` 是 BDF 时置位（D2）。
- `fdt.c`：`pcie@3f000000` 节点的条件从“非实时”改成“非实时，或实时且有 PCI 功能”。实时那份只有 `compatible`
  （`pci-host-ecam-generic`）、`device_type`、`#address-cells` / `#size-cells`、`bus-range = <0 0>`、`reg`（ECAM，总线 0 的 1 MB）、
  `ranges`（32 位内存窗口 `0x10000000`–`0x3f000000`，GPA = HPA）；没有 `interrupt-map`、`msi-map`、`#interrupt-cells`、`dma-coherent`
  （INTx / MSI / DMA 都不在范围）。节点只描述总线，“只有那个功能”由 hypervisor 的 ECAM 陷入保证：别的 BDF 读全 1。
- `/chosen` 加 `linux,pci-probe-only = <1>`：BAR 是 hypervisor 放好的，而且 `pci_vdev` 不让 BAR 移动；不加的话 Linux 的
  `pci_host_probe` 会自己重新分配 BAR，写进去被丢弃，guest 以为 BAR 在别处。probe-only 下 Linux 只 claim 现有的 BAR（Xen 给 dom0 也这样做）。
- `stage2_build_test` 加断言：DM 布局的 ECAM 等于 `BOARD_PCIE_ECAM`，MMIO 窗口起点等于 `BOARD_PCIE_MMIO` 且盖住整个
  `BOARD_PCIE_MMIO_SIZE`——GPA = HPA 成立的前提。
- `main.c` 的 `shortcut:` 注释更新：仍只有实时 VM 接 `--pt`（非实时 VM2 的 DM PCI 总线会被 hypervisor 的窗口盖住）。

### D8 构建与 gate：新 profile `linux_smmu`

`CONFIG_ARM_SMMUV3` 打开后，没有 `iommu=smmuv3,highmem-ecam=off` 的机器一访问 SMMU / 低端 ECAM 就外部中止。所以不能给默认的
`HV_GUEST=linux`（`make`、`make run` 用它）打开，也不能改 `qemu_virt_defconfig`（所有 SVM 场景都用它）。新加 profile
`linux_smmu` = `linux` + `-DCONFIG_ARM_SMMUV3=1`，只有 `linux-gate-images`（`make test-linux` 与 `make test-soak`）用它，同时
`LINUX_GATE_ENV` 带上 `QEMU_EXTRA_ARGS="-machine iommu=smmuv3,highmem-ecam=off -device edu,addr=2"`。

镜像大小：`linux_smmu` 加上 SMMU 驱动后栈顶到 `0x40203c70`，超出 EL2 那张 L3 表（`0x40200000`）。这个 profile 用
`-DCONFIG_IOMMU_POOL_PAGES=16`（默认 32）：一个域（VM1 的 256 MB，2 MB 块）只要几页，栈顶回到 `0x401f3c70`，留 48 KB。

### D9 设计模式（GoF）检查

- **Bridge（复用）**：`vm_arch_dev_*` 钩子不变，arm64 一侧按 id 的范围分给 `pt_pci.c` 或 `pt_mmio.c`，与 x86 的同一钩子对称。
- **Proxy（复用）**：`pci_vdev` 仍是主机配置空间的保护代理；运行期的功能和静态的走同一个 `ecam_access`。
- **Chain of Responsibility（复用）**：VM 的 MMIO 总线按区间分派；窗口不在时，`0x3f000000` 落到链的下一环（转给 DM），窗口在时
  hypervisor 认领。撤窗口就是把这一环拿掉，没有新加分派逻辑。
- **Template Method（放弃，同上一片）**：静态与运行期 assign 共用 `pt_check` + `take` 两个函数就够，不为错误码映射再抽钩子。
- **Strategy（放弃）**：每类设备（平台 / PCI）一个 ops 表——两类、一个分界值，`if` 足够。

## 与参照的差异

| 参照 | 做法 | 这里 |
|---|---|---|
| ACRN `hcall_assign_pcidev` → `vpci_assign_pcidev` | 设备先在 Service VM 的 vpci 里，assign 时 `deinit_vdev` 后移进 User VM 的 vpci，带 `virt_bdf`、BAR、INTx；要求设备有 FLR / PM 复位 | Service VM 从来看不到这个功能（D1）；只带 BDF，guest BDF = 主机 BDF，BAR GPA = HPA；静默只关命令寄存器，没有 FLR（edu 没有） |
| ACRN DM 的 `passthrough.c` | DM 读 sysfs 拿 BAR，在自己的虚拟 PCI 总线上给 RTVM 摆好 | DM 不知道 BAR 在哪，设备树只给窗口，guest 以 probe-only 方式 claim hypervisor 放好的 BAR |
| Xen vPCI（arm，`has-pci`） | dom0 拥有主机桥并枚举，hypervisor 给 domU 陷入 ECAM；dom0 的树里 `linux,pci-probe-only` | 枚举是 hypervisor 自己做的（上一片），VM0 没有 PCI；DM 拉起的 VM 的树用同一个 probe-only |
| bao | 没有 PCI，设备按 MMIO 区间与 StreamID 静态分配 | — |
| xvisor | ARM 上没有 PCI 直通 | — |

## 时序

```mermaid
sequenceDiagram
    participant DM as hyper-dm --rtvm --pt 0x10（VM0）
    participant HC as hypercall.c
    participant P as pt_pci.c
    participant I as iommu.c / SMMUv3
    participant B as VM2 的 MMIO 总线
    participant G as 实时 VM2（Linux）
    DM->>HC: VM_CREATE、亲和（实时）、SET_MEMSEG
    DM->>HC: HC_DEV_ASSIGN(2, 0x10)
    HC->>P: vm_arch_dev_assign → pt_pci_dev_assign
    P->>P: pt_check（EHYP / dev_win / EUNSET / EPAGE）、静态 pt_bdf、空槽
    P->>B: mmio_bus_register(ECAM 16 MB, ecam_access)
    P->>I: iommu_assign：只记归属（STE 保持 abort）
    P->>P: BAR0 GPA = HPA 进 Stage-2，vdevs 槽
    DM->>G: 设备树（pcie@3f000000，probe-only）、START
    G->>B: ECAM 读 00:02.0 → pci_vdev（1234:11e8）；别的 BDF → 全 1
    G->>G: BAR0 读写（Stage-2 直通）
    Note over DM: SIGTERM：left running，DM 退出；VM2 照常
    G->>G: poweroff
    Note over HC: Service VM：pause、destroy
    HC->>P: vm_arch_destroy → pt_pci_vm_release（撤窗口）
    HC->>P: vm_arch_dev_quiesce → 命令寄存器关（quiesced）
    HC->>I: iommu_vm_release（归属释放）
```

```mermaid
classDiagram
    class pt_mmio_c {
        vm_arch_dev_assign(m, dev)
        vm_arch_dev_deassign(m, dev)
        vm_arch_dev_quiesce(m)
        dev ≤ 0xFFFF → pt_pci
    }
    class pt_pci_c {
        vdevs[NR_VMS][2]
        pt_check(p)
        take(m, k, p)
        pt_pci_vm_assign(m)  静态
        pt_pci_dev_assign(m, bdf)  运行期
        pt_pci_dev_deassign(m, bdf)
        pt_pci_vm_quiesce(m)
        pt_pci_vm_release(m)
        ecam_access()
    }
    class mmio_c {
        mmio_bus_register()
        mmio_bus_unregister()  新
        mmio_bus_has()
    }
    class iommu_c {
        iommu_assign()  post-launched 不 attach
        iommu_release()
        iommu_vm_release()
    }
    class vm_c {
        vm_arch_create → pt_pci_vm_assign
        vm_arch_destroy → pt_pci_vm_release
    }
    class dm_fdt_c {
        guest_dt.pt_pci
        pcie@3f000000（实时 + PCI）
        chosen: linux,pci-probe-only
    }
    pt_mmio_c --> pt_pci_c
    vm_c --> pt_pci_c
    pt_pci_c --> mmio_c
    pt_pci_c --> iommu_c
    pt_pci_c --> pci_vdev : Proxy
    dm_fdt_c ..> pt_pci_c : 同一 ECAM / 窗口（stage2_build_test 对照）
```

## C 编码规范（ACRN 指南）

新增代码按 `docs/reference/acrn/c_coding_guidelines.rst` 写：无递归、无 VLA、显式无符号常量、每个函数单一出口以外的提前返回只用于参数
拒绝（与本文件已有风格一致）、循环变量不在循环体内改。没有例外。

## 测试

- host（`make host-test`）：
  - `pt_pci_test` 新 `test_runtime`（VM2，没有静态配置）：ENODEV / EPERM（ISA 桥）/ EBUSY（ECAM 页或 BAR 在 VM0 的窗口下、VM1 的
    `pt_bdf`）/ EINVAL（不足一页、没放置、没有 SMMU），这些都不碰 IOMMU、Stage-2 和总线；成功时 `iommu_assign`、两个内存 BAR 的映射、
    窗口以 VM2 为 ctx 注册、经窗口读到功能 ID 而别的 BDF 全 1；SMMU 拒绝时不占槽、窗口留着；静默后命令寄存器低 3 位为 0、INTx Disable、
    sizing 清掉；deassign 只撤自己持有的，静默、拆两个 BAR、`iommu_release`、撤窗口；映射失败时拆、释放、撤窗口；`pt_pci_vm_release`
    撤运行期窗口、不撤静态 VM1 的；VM1 的静态功能 deassign → ENODEV。构建改为 `NR_VMS=3`。
  - `pt_mmio_test`：≤ `0xFFFF` 的 id 交给 `pt_pci_dev_*`（返回值原样带回），`0x10000` 不是；quiesce 调到 `pt_pci_vm_quiesce`。
  - `mmio_test`：按基址撤一项，其余照常应答，空出的槽可以再注册；撤不存在的 → -1。
  - `guest_fdt_test`：实时 + `pt_pci` 的树有 `pcie@3f000000` 与 `linux,pci-probe-only`，没有 `rtc`、`interrupt-map`、`msi-map`；非实时时
    `pt_pci` 不改变树（逐字节相同）；默认树没有 probe-only。
  - `stage2_build_test`：DM 布局的 PCI 窗口等于 board 的（D7）。
- `make test-linux`（新 initramfs：只换 `/hyper-dm`）新增 HV-037/ARM 段，在 DM-013 段之后：
  1. VM0：`/sys/bus/pci/devices` 为空、设备树没有 `pcie` 节点（D1）。
  2. `hyper-dm --rtvm --pt 0x10`：hypervisor 打印 `[hv] PCI 0:2.0 1234:11e8 -> VM2` 与 `BAR0 mem 0x10000000 +0x100000`。
  3. VM2：设备树是 DM-013 的那份加 `pcie@3f000000`，`/chosen/linux,pci-probe-only` 存在；`/sys/bus/pci/devices` 只有 `0000:00:02.0`，
     vendor / device `0x1234` / `0x11e8`，sysfs 的 BAR0 等于日志里的地址；`config` 前 4 字节 `11e81234`；向 BAR0 寄存器写别的地址读回不变；
     打开解码后 BAR0 偏移 0 读 `0x010000ed`、偏移 4 写 x 读回 `~x`；经 ECAM 读 `00:00.0`、`00:01.0`（主机上真有 virtio-net）全 1。
  4. VM0：SIGTERM DM，退出码 0，日志有 `device 0x10 assigned` 与 `real-time, left running`。
  5. VM2：配置 ID 与 BAR（新值）仍应答。
  6. VM2 poweroff；VM0 pause、destroy（`[hv] VM2: PCI 0:2.0 quiesced`）；之后 `hsm_test`：create、assign 0x10 → 0（收回了）、
     再 assign → -16、`0x0`（host bridge）→ -1（EPERM）、`0x18`（没有这个功能）→ -19、deassign → 0（再一次 quiesced）、assign → 0、
     destroy。
  7. VM1 里 `hsm_test 1 dev assign 2 0x10` → -1（EPERM：只有 Service VM 能 assign）。
  8. VM1 关机、HSM-002 的生命周期段之后（VM1 EMPTY）：create VM1、assign 0x10 → 0（静态 VM：建域、attach）、destroy →
     `[hv] SMMUv3: StreamID 0x10 detached, aborted again`（detach + 域拆除第一次在 gate 里跑），再 assign 给 VM2 成功后 destroy。

## 结果

提交：`[arch][feat] arm64: run-time PCI assignment for DM-launched VMs`、`[tests][test] arm64: Linux gate on SMMUv3 with a
passed-through edu`，加本文档的 docs 提交。新 initramfs 只换了 `/hyper-dm`，sha256 `f2058a0db1e08aeccfa61cfd61e5e730c71d584a5dc1eecfa267b68afe4187ec`
（`tests/linux-gate.sha256` 第 2 行已改）；内核 Image 不变（已有 `PCI_HOST_GENERIC`，guest 不需要 `ARM_SMMU_V3`）。

| Gate | 结果 |
|------|------|
| `make host-test` | rc 0；`pt_pci` 111、`pt_mmio` 26 + 13、`guest_fdt` 64、`stage2_build`、`mmio` 全过 |
| `make` / `make dm` / `make -s dm-x86` / `check-arch-boundary` | 通过 |
| `make test-linux` | 3 次绿（`Linux XVM PASS`，两行 `HV-037/ARM:` 证据都在），rebase 到 develop 后再绿一次 |
| `make test` | ALL PASS（唯一 FAIL 行是 pause-confirm 的预期负例） |
| `make test-x86`（SVM / VMX） | 9 / 9 PASS |
| `test-x86-linux`、`test-x86-dm`（SVM / VMX） | PASS |

关键证据（`test-linux` 第二段）：`static VM1 given 00:02.0 at run time (SMMU domain, attached); destroy: quiesced, StreamID detached and
aborted, domain freed; VM2 took it after`——SMMU detach 与域拆除第一次在 gate 里跑到。

变异（全部被抓住）：

| 位置 | 变异 | 抓住它的 |
|------|------|----------|
| `pt_pci_dev_assign` | 不查静态表 / 不查 SMMU / EUNSET、EPAGE 映射错 | `pt_pci_test` |
| `pt_pci_dev_assign` | 失败后不撤窗口 / 不登记窗口 / `take` 失败不回滚 | `pt_pci_test` |
| `pt_pci_dev_deassign` | 能撤静态功能 / 最后一个撤掉后留窗口 / 不静默 | `pt_pci_test` |
| `quiet` | 不清 sizing / 不关 bus master | `pt_pci_test` |
| `pt_pci_vm_release` | 留窗口 / 撤掉静态 VM 的窗口 | `pt_pci_test` |
| `configured` | 比较 `bdf + 1` | `pt_pci_test` |
| `vm_arch_dev_*` | BDF 上界 `0xFFFE` / quiesce 漏掉 PCI | `pt_mmio_test` |
| `mmio_bus_unregister` | 空操作 | `host_test`（mmio） |
| DM `fdt.c` | 不写 probe-only / 实时 pcie 留 `interrupt-map` | `guest_fdt_test` |
| `pt_pci_dev_assign` | 不登记运行期 ECAM 窗口（镜像副本里跑 gate） | `make test-linux`：VM2 RCU stall，`vm2 interactive shell` 超时 |

gate 抓不到、只有 host 测试守着的：`linux,pci-probe-only` 缺失（edu 在 QEMU 上会被分到同一地址，dmesg 的 "assigned" 检查是弱信号）、
`pt_pci_vm_release`。

## 已知缺口

- **DMA**：DM 拉起的 VM 的功能 DMA 一律被挡，域不镜像 `MEM_REGION`（`iommu.c` 的 `shortcut:`，下一票）。
- **INTx / MSI**：实时 VM2 的树没有 `interrupt-map` / `msi-map`，edu 的中断不可用。
- **非实时 VM 接 `--pt`**：DM 的 PCI 总线会被 hypervisor 的窗口盖住（`main.c` 的 `shortcut:`）。
- **虚拟 BDF / 可重定位 BAR**：未做。
- **复位**：静默只关命令寄存器，没有 FLR（edu 没有）。
- 只在 QEMU（TCG）上验证。
