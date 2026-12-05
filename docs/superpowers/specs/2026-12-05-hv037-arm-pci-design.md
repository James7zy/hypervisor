# HV-037/ARM：arm64 的 hypervisor 侧 PCI（枚举、BAR 放置、ECAM 陷入）

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。
**时间盒**：8 小时（2026-12-05 00:52 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：通用（新的 `common/pci/`：从 x86 搬来的枚举与 `pci_vdev`，新写的 BAR 放置）+ ARM（`arch/arm64/guest/pt_pci.c`、
`pci_ecam.c`，`svm_smmu` 测试 profile）+ x86（只是搬家：`pci_vdev.c` 与枚举移出，`pci_pt_log` 多一个前缀参数，行为不变）。
**ABI**：不变。没有新调用；`vm_config_arch.pt_sid[]` 改名为 `pt_bdf[]`（静态配置，不是 ABI）。
**风险**：R3（隔离：VM 只能碰到分给它的功能的配置空间与 BAR；BAR 映射进 Stage-2）。

## 目标

HV-028/ARM 的 smmu 场景把 edu 的整个 ECAM 页和 BAR 窗口原样映射给 VM1（`board.h` 的 `dev_win`）：VM 能写任何配置寄存器（BAR、命令），
没有归属检查。本片让 arm64 有 x86 那样的 hypervisor 侧 PCI：

- 主机 ECAM 访问与总线 0 枚举（QEMU virt，`highmem-ecam=off`，`BOARD_PCIE_ECAM` = `0x3f000000`）；没有固件，hypervisor 自己把 BAR
  放进 `BOARD_PCIE_MMIO`。
- VM 的 ECAM 窗口陷入：分给它的功能由 hypervisor 模拟配置空间（复用 x86 的 `pci_vdev`），未分配的 BDF 读全 1、写丢弃。
- BAR 按 GPA = HPA 映射进 Stage-2（与 x86 同一规则）。
- smmu 场景改走陷入路径，DMA 结果不变。

不做：Linux gate 的 SMMUv3 与 DM 拉起的 VM 的 `--pt`（下一票）、MSI、虚拟 BDF / 可重定位 BAR、桥后面的设备。

验收：`make test` 的 smmu 场景经陷入的 ECAM 读到 edu 的 ID，BAR 读写可用，DMA 仍只落在 VM1；反例：未分配的 BDF 读全 1，BAR 写不能把 BAR
挪到别的 VM 的地址上。host 测试覆盖枚举与 BAR 放置。x86 gate（含 VMX）不回退。

## 现状（读代码核实）

| 项 | arm64（改前） | x86 |
|---|---|---|
| 配置访问 | 无 | `arch/x86/common/pci.c`：0xCF8/0xCFC，带锁 |
| 枚举 | 无 | 同一文件的 `pci_scan`：总线 0 与桥后，写全 1 测 BAR 大小 |
| BAR 放置 | 无固件，没人放 | 固件（SeaBIOS）放好，hypervisor 只记录 |
| 配置空间模拟 | 无：`svm_smmu` 把 ECAM 页给 guest | `pci_vdev.c`：只依赖 `pci_cfg_read/write` 与 `struct pci_pdev`，与架构无关 |
| 直通配置 | `pt_sid[]`：只调 `iommu_assign` | `pt[].bdf`：检查、`iommu_assign`、`map_bars`、`vdevs` 槽 |
| VM 的陷入 | 没有 ECAM 区间 | `cfg_port`（PIO 总线） |

另外两点在实现中测得：
- QEMU virt 默认带一张 virtio-net-pci（`00:01.0`，没有 `-nic none`），所以 smmu 场景的总线 0 有 4 个功能：host bridge、virtio-net、两台 edu。
- `svm_smmu` 构建的镜像（`0x40080000` 到栈顶）原本只差 592 字节就压到 `0x40200000`（SVM 的 RAM）；`pci_pdevs`（5 KB）把 SMMU 驱动的
  16 KB 对齐的 `.bss` 推过了下一个边界。

## 决定

### D1 把架构中立的部分搬进 `common/pci/`，不另写一份

`pci_vdev.c` 整个、`pci_scan`（`scan_bus`、`probe_bar`）、`pci_bar_size`、`pci_pt_hyp`、`pci_pt_log` 都只靠 `pci_cfg_read/write`，
搬到 `hypervisor/common/pci/`，公共头文件 `include/pci.h`。x86 的 `pci.c` 只留配置机制一与按 x86 配置表的检查（`pt_one`：要查
`arch.pt[]`、vLAPIC / vIOAPIC 页），`pci.h` 只留这两个检查的原型并包含 `<pci.h>`。这比在 arm64 复制一份扫描和配置空间过滤更小、
以后只有一处要改。代价是改动碰到 x86（所以 x86 与 VMX 的 gate 全跑）。

- `pci_pt_log` 多一个前缀参数：x86 传 `"x86:"`，输出与原来逐字相同（x86 的 expect 文件靠这两行）；arm64 传 `"[hv]"`。
- 扫描满表的提示去掉了 `x86:` 前缀（没有测试看它）。
- `PCI_PT_E*` 错误码一起搬到 `<pci.h>`，两边共用。

### D2 配置访问：arm64 的 `pci_ecam.c`

`pci_cfg_read/write` 在 arm64 上是 ECAM 的一次 Device-nGnRE 读写（EL2 的 L1[0] 设备块已覆盖 `0x3f000000`）。每次访问是一条单拷贝原子
的 load / store，没有 0xCF8 那种共享地址锁存器，所以不加锁。窗口外的总线（`BOARD_PCIE_ECAM_SIZE` = 16 MB，16 条总线）读全 1、写丢弃，
防止一个桥的次级总线号把访问带到 `0x40000000` 之后的 RAM（hypervisor 镜像就在那里）。

单独成文件是为了 host 测试：`pt_pci.c` 的逻辑在 host 上配一个假的配置空间编译，ECAM 的 volatile 指针只在 `pci_ecam.c` 里。

### D3 只在 `CONFIG_ARM_SMMUV3` 构建里扫描

低端 ECAM 只在 `highmem-ecam=off` 的机器上存在，访问不存在的 ECAM 会外部中止（和不存在的 SMMU 一样，HV-028/ARM 不读设备树的理由同样
成立）。直通 DMA 设备必须有 SMMU（ADR-0043），没有 SMMU 时 PCI 直通全部会被 `iommu_assign` 拒绝，扫描也就没有用处。所以 `cpu_arch_init`
在已有的 `#ifdef CONFIG_ARM_SMMUV3` 块里、`smmuv3_init` 之前调 `pt_pci_init()`，不新加配置项；Kconfig 的帮助文字写明这个构建要求
`iommu=smmuv3,highmem-ecam=off`。默认构建里 `pci_n_pdevs` = 0、没有 `pt_bdf`、不注册 ECAM 区间，行为不变。

`common/pci/` 与 `pt_pci.c`、`pci_ecam.c` 在所有构建里都编译（`common/` 的目标文件不分架构，链接需要 `pci_cfg_*`），只是默认构建不调用。

### D4 BAR 放置：`pci_place_bars(base, size)`（通用）

总线 0 的内存 BAR，**从大到小**（大小相同按 BDF、BAR 序号），每个按自身大小对齐、至少对齐到一页，所以任何两个 BAR 不共用一页（GPA = HPA
映射以页为单位）。32 位 BAR 必须整个在 4 GB 以下，64 位 BAR 不限（高半写 0 或真实高位）。放不下的保持 0 并打印一行，之后点名它的 VM 被
`PCI_PT_EUNSET` 拒绝。I/O BAR 与 ROM BAR 不放置（ROM 由 `pci_vdev` 读成 0）。不打开解码：guest 经 `pci_vdev` 打开 Memory Space 时
`restore_bars` 写回放置的地址。

从大到小是 Linux `pci_assign_unassigned_resources` 的做法，对 2 的幂大小的 BAR 不留碎片；在 QEMU 上它让两台 1 MB 的 edu 先拿到
`0x10000000` 与 `0x10100000`，与 BDF 顺序无关（virtio-net 在 `00:01.0`）。

`shortcut:`：只放总线 0。桥后的 BAR 还要编程桥的窗口；有带桥的板子时再做。

放在 `common/` 而不是 arm64：逻辑只依赖 `pci_pdevs` 与配置访问，host 测试直接编译它；x86 不调用。

### D5 VM 的配置：`pt_bdf[]` 取代 `pt_sid[]`

`vm_config_arch.pt_sid[2]`（只调 `iommu_assign`）改名 `pt_bdf[2]`：列出的是 PCI 功能的 BDF，StreamID 就是 BDF（QEMU virt 的 `iommu-map`
恒等，HV-028/ARM 已经依赖这一点）。与 x86 的 `pt[].bdf` 对应。没有别的用户；ADR-0043 里 `pt_sid` 的字样是当时的调用点描述，不改 ADR。

### D6 `vm_arch_create` → `pt_pci_vm_assign`：先检查，再 DMA，再 BAR，再配置空间

对 `pt_bdf[]` 的每一项（顺序与 x86 `x86_vm_pt_assign` 相同）：

1. 找到记录（`ENODEV`），不是 hypervisor 自己的（`pci_pt_hyp`：host / ISA 桥、IOMMU，`EHYP`）。
2. 没有哪个 VM 的 `dev_win` 盖住它的 ECAM 页（`EOVERLAP`：否则那个 VM 能原样写它的配置空间）。
3. 每个内存 BAR：已放置（`EUNSET`）、整页（`EPAGE`，与 x86 相同的 `shortcut:`）、没有哪个 VM 的 `dev_win` 盖住它（`EOVERLAP`：GPA 一侧
   是本 VM 的映射冲突，HPA 一侧是别的 VM 原样碰到这组寄存器）。
4. `iommu_assign(m, bdf)`：没有 SMMU 或已被别人持有就失败——**唯一归属由 IOMMU 表保证**，不另记。
5. 每个内存 BAR `vm_arch_mem_region(MAP, base, base, size, R|W|DEVICE)`。
6. 记进 `vdevs[vm][k]`，打印 `[hv] PCI 0:2.0 1234:11e8 -> VM1` 与 BAR。

任何一步失败返回 -1，`vm_arch_create` 原有的 `undo`（`iommu_vm_release`、`ptdev_release_vm`、`stage2_destroy`）收拾，VM 不启动。

不需要检查的（写成 `_Static_assert`）：PCIe 的 BAR 窗口与 ECAM 在 hypervisor 自己服务的页（GIC、vuart、vwdt、io_req）之上、在每个
VM 的 RAM（`0x40000000` 起）之下；BAR 记录是 hypervisor 自己放的，只会落在窗口里；放置保证 BAR 之间不重叠。

### D7 ECAM 陷入：`ecam_access`（ACRN 的 `vpci_mmio_cfg_access`）

`vm_arch_devices_init` 给每个 `pt_bdf[0] != 0` 的 VM 在它的 MMIO 总线上注册 `[BOARD_PCIE_ECAM, +16 MB)`（guest BDF = 主机 BDF，所以窗口
也在主机的位置）。处理函数按偏移算 BDF 与寄存器：

- 本 VM 的功能、寄存器 < 0x100、1 / 2 / 4 字节自然对齐：交给 `pci_vdev_read/write`（BAR 不动但可测大小，命令寄存器只放行
  Memory / Bus Master / INTx Disable，其余头部写丢弃，能力区透传）。
- 其余一律读全 1（按访问宽度）、写丢弃：别的 BDF（包括 host bridge 和别的 VM 的功能）、扩展配置空间（Linux 把 0x100 读全 1 当作没有扩展
  空间）、8 字节或不对齐的访问。处理函数总是返回 0，不会让 VM 被 park。

`shortcut:` 不加锁：同一 VM 的两个 vCPU 同时改命令寄存器会丢一次写，只影响它自己的设备（x86 的 `cfg_port` 相同）。

### D8 smmu 场景：VM1 走陷入路径，VM0 保持原样

- VM1：`BOARD_SVM2_SMMU_PT` 只剩 `.arch.pt_bdf = { 0x10 }`，不再有 ECAM 页与 BAR 窗口的 `dev_win`。
- VM0：仍原样拿到 `00:03.0` 的 ECAM 页与 BAR 窗口、没有 StreamID——它模拟“没分给任何 VM 的 DMA 主设备”，是 SMMU 默认 abort 的反向判据。
  这是测试 profile 专用的配置，与 HV-028/ARM 一样，不是直通的设计。

### D9 链接脚本：`.bss` 按对齐从大到小排

`svm_smmu` 的镜像只差 16 字节就越过 `0x40200000`。原因不是总量，而是对齐空洞：SMMU 的流表要求 16 KB 对齐，它所在的目标文件 `.bss`
前面空了 0x2e50 字节。`*(SORT_BY_ALIGNMENT(.bss*))` 让大对齐的段先排，空洞消失，栈顶从越界 16 字节变成留出约 17.5 KB
（`0x401fb9f0`）。只改排列，不改 `__bss_start/__bss_end`、W^X 的边界和总大小。所有 arm64 构建都受影响，所以 `make test` 与
`make test-linux` 全跑。

### D10 设计模式（GoF）检查

- **Proxy（复用）**：`pci_vdev` 就是主机配置空间的保护代理；arm64 不写第二个配置空间模拟器，只是把它从 x86 搬到 `common/`。
- **Bridge（复用）**：`pci_cfg_read/write` 是通用枚举与各架构配置机制之间的接缝（x86 端口、arm64 ECAM），与 `iommu_arch_*` 同一形状：
  编译期选一个实现（ADR-0032），没有函数指针表。
- **Chain of Responsibility（复用）**：MMIO 总线按区间分派到 `ecam_access`；arm64 的 VM 没有第二环（没有 DM 的 PCI 总线），未认领的 BDF
  在处理函数里直接答全 1。
- **Template Method（放弃）**：把 `vm_x86.c` 的 assign 流程（检查 → IOMMU → BAR → 槽）抽成带钩子的通用函数。两边的检查不同
  （x86 查配置表、APIC 页；arm64 查 `dev_win`、ECAM 页），x86 还有运行期 assign、INTx、quiesce；抽出来要多一组钩子，换来的只是十几行循环。
- **Strategy（放弃）**：可替换的 BAR 放置策略——只有一种板子要放置。

## 与参照的差异

| 参照 | 做法 | 这里 |
|---|---|---|
| ACRN `hw/pci.c` | 启动时扫描所有总线（桥位图），记录 pdev、能力；BAR 由固件放好 | 同样的扫描（就是 x86 那份），总线 0 的 BAR 由 hypervisor 放置（ACRN 没有这一步） |
| ACRN `dm/vpci/vpci.c` | `vpci_mmio_cfg_access` 按 ECAM 偏移算 BDF，`pci_is_valid_access` 不过的读 `~0`；找不到 vdev 时 post-launched VM 交给 DM | 相同的解码与全 1；没有 DM 那一环；vdev 用的是 HV-027 的 `pci_vdev`（固定过滤，没有每个寄存器的 handler 表） |
| ACRN `vdev_pt_write_vbar` | BAR 写触发 EPT 重映射，可以挪 | BAR 不动（GPA = HPA），只回答测大小 |
| Xen vPCI（arm，`has-pci`） | 为 dom0 / domU 陷入 ECAM，BAR 由 dom0 / 固件放好，BAR 写改 p2m | 结构相同；不做 MSI / MSI-X、不重映射 |
| xvisor | 只有 x86 的 legacy 主机 PCI，ARM 上没有 PCI 直通 | — |
| bao | 没有 PCI：设备按 MMIO 区间与 SMMU StreamID 静态分配 | 本片以前的 arm64 就是这样（`dev_win` + `pt_sid`） |

## 时序

```mermaid
sequenceDiagram
    participant C as cpu_arch_init（pCPU0）
    participant P as pt_pci.c
    participant N as common/pci
    participant E as pci_ecam.c
    participant V as vm_arch_create（VM1）
    participant I as iommu.c / SMMUv3
    participant G as VM1
    C->>P: pt_pci_init()
    P->>N: pci_scan()
    N->>E: pci_cfg_read/write（测 BAR 大小）
    P->>N: pci_place_bars(BOARD_PCIE_MMIO)
    N->>E: 写 BAR（从大到小，解码保持关）
    C->>I: smmuv3_init()
    V->>P: pt_pci_vm_assign(VM1)
    P->>P: pt_check：EHYP / ECAM 页与 BAR 不在任何 dev_win 下 / EUNSET / EPAGE
    P->>I: iommu_assign(VM1, 0x10)
    P->>V: vm_arch_mem_region(MAP, BAR, BAR)
    Note over P: vm_arch_devices_init：VM1 的 MMIO 总线注册 ECAM 16 MB
    G->>P: 读 0x3f010000（Stage-2 fault → ecam_access）
    P->>N: pci_vdev_read → 1234:11e8
    G->>P: 写 BAR0 = VM0 的 BAR
    P->>N: pci_vdev_write：丢弃（BAR 不动）
    G->>P: 读 00:03.0 / 0x100 / 8 字节
    P-->>G: 全 1
    G->>P: 命令寄存器 = Memory | Bus Master
    P->>N: restore_bars，打开解码
    G->>G: BAR 读写、edu DMA（经 SMMU 域）
```

```mermaid
classDiagram
    class pci_h {
        pci_pdevs[32] pci_n_pdevs
        pci_cfg_read() pci_cfg_write()
        pci_scan() pci_place_bars()
        pci_pt_hyp() pci_pt_log()
        pci_vdev_read() pci_vdev_write()
    }
    class common_pci_c {
        scan_bus() probe_bar()
        pci_place_bars()
    }
    class pci_vdev_c {
        bar_mask() restore_bars() keep_hw()
    }
    class x86_pci_c {
        0xCF8/0xCFC 加锁
        pci_pt_check() pci_pt_dyn_check()
    }
    class pci_ecam_c {
        ECAM load/store
    }
    class pt_pci_c {
        vdevs[NR_VMS][2]
        pt_pci_init()
        pt_pci_vm_assign()
        pt_pci_devices_init()
        ecam_access()
    }
    class vm_x86_c {
        vdevs[NR_VMS][X86_PT_MAX]
        cfg_port()
    }
    common_pci_c ..|> pci_h
    pci_vdev_c ..|> pci_h
    x86_pci_c ..|> pci_h : pci_cfg_*（x86）
    pci_ecam_c ..|> pci_h : pci_cfg_*（arm64）
    pt_pci_c --> pci_h
    vm_x86_c --> pci_h
    pt_pci_c --> iommu_c : iommu_assign
    pt_pci_c --> mmio_c : mmio_bus_register
```

## C 编码规范（ACRN 指南）

新增与修改的代码按 `docs/reference/acrn/c_coding_guidelines.rst` 写：无 VLA、无递归新增（`scan_bus` 的有界递归是搬来的旧代码，深度 ≤ 8）、
显式无符号常量、循环变量不在循环体内改。例外：`pci_place_bars` 用 `for (;;)` 加内部 `return` 选出下一个最大的 BAR（每轮至少标记一个，
最多 `PCI_PDEV_MAX × 6` 轮），比先排序再遍历少一个数组。

## 测试

- host（`make host-test`）：
  - 新 `pt_pci_test`（`pt_pci.c` + `common/pci/pci.c` + `pci_vdev.c`，假的 ECAM）：
    - 枚举：多功能设备跳过空功能、单功能设备不读 `.1`（假总线在 `00:07.1` 也应答）、桥不记录但扫描它后面的总线、I/O 与 64 位 BAR 的大小；
    - 放置：从大到小、同大小按 BDF、64 位 BAR 的高半被写（原值是垃圾）、小于一页的 BAR 各占一页、I/O 与总线 1 不放、1 GB 放不下、
      解码保持关；跨 4 GB 的窗口里 64 位 BAR 可以过 4 GB、32 位的不行；
    - `pt_pci_vm_assign`：成功时 `iommu_assign` 与 BAR 映射的参数（I/O BAR 不映射）；`ENODEV`、`EHYP`、ECAM 页在别的 VM 窗口下、BAR 在
      窗口下、`EPAGE`、`EUNSET`（放不下、桥后）都在碰 IOMMU 之前拒绝；第二项失败、IOMMU 失败、映射失败都返回 -1；
    - ECAM 窗口：只给有 `pt_bdf` 的 VM 注册；本 VM 功能的 ID、测大小、BAR 挪到 VM0 的地址被丢弃、命令寄存器生效；别的 BDF、host bridge、
      总线 1、0x100、8 字节、不对齐、别的 VM 的视角都读全 1，且这些写一次也没到达设备。
  - `x86_pci_test` 多编一个 `common/pci/pci.c`；`x86_pci_vdev_test` 改名 `pci_vdev_test`（源文件搬家）。
- `test-qemu-smmu`（进 `make test`）：
  - hypervisor 打印 `[hv] PCI: 4 devices, BARs placed from 0x10000000`、`[hv] PCI 0:2.0 1234:11e8 -> VM1`、`[hv]   BAR0 mem 0x10000000 +0x100000`；
  - VM1 第 0 步：经陷入的 ECAM 读到 `0x11e81234`，BAR0 = `0x10000000`，写全 1 读回 `0xfff00000`，写 VM0 的 BAR 地址后仍是
    `0x10000000`，host bridge、`00:03.0`、`0x100`、8 字节读全 1；打开解码后 edu 的 ID 寄存器与 liveness 寄存器（写 x 读 ~x）正常；
  - 原有 DMA 结果不变（域内到达、自己的后备 PA 被挡并报故障、VM0 未分配的设备被 abort）；
  - VM1 最后经自己的窗口把 `00:03.0` 的 BAR 写成自己的地址、关掉它的解码；一秒后 VM0 原样读自己的 ECAM 页，BAR 与解码都没变；
  - forbid 多了 `WRONG`、`CHANGED`、`refused`、`not reachable`；
  - 第二次启动（`virt-9.1`，SMMU 被拒）：`[hv] VM1: PCI 0x10 not assigned (no SMMU, or the SMMU refused)`，VM1 不启动。

## 结果

在 develop `fa855e3` 上全部跑过一遍；rebase 到 `8ea524b`（HV-038 寄存器陷入，只动 arm64）之后重跑了 ARM 的全部 gate，x86 的结果沿用
（上游没有动 x86 与共用 PCI 代码）。约 1.5 小时完成，在时间盒内。

| 检查 | 结果 | 关键证据 |
|---|---|---|
| `make host-test` | 0 | `pt_pci PASS (81 assertions)`、`pci_vdev PASS (28)`、`x86_pci PASS (46)` |
| `make`、`make dm`、`make -s dm-x86` | 0 / 0 / 0 | 无警告 |
| `make test` | 0 | 全部 ALL PASS；唯一的 `service reported quiescence FAIL` 是 pause-fault 故意的反向判据。smmu 两次启动见上文的行 |
| `make test-linux` | 0 | 钉住的 Image / initramfs 校验 OK，`Linux XVM PASS` |
| `make test-x86`（SVM） | 0 | 9 PASS；`pt.txt` 的 `x86: PCI 0:4.0 1234:11e8 -> VM1` 与 `x86:   BAR0 mem` 逐字不变 |
| `make test-x86-linux` / `make test-x86-dm`（SVM） | 0 / 0 | `x86 Linux PASS (SVM)`；`x86 DM PASS`，HV-037/AMD 段不变 |
| `make test-x86 X86=vmx` | 0 | 9 PASS（含 `vmx-pt.txt`） |
| `make test-x86-linux X86=vmx` / `make test-x86-dm X86=vmx` | 0 / 0 | `x86 Linux PASS (VMX)`；`x86 DM PASS` |

`svm_smmu` 的栈顶：排序前越界 16 字节，排序后 `0x401fb9f0`。

**变异**（各做一次，确认失败后还原，`git diff` 干净）。host（`pt_pci_test`）：

| 变异 | 被谁抓到 |
|---|---|
| 放置不限总线 0 | 总线 1 的 BAR 拿到地址，后面的 BAR 全部错位 |
| 从小到大放置 | edu 不在 `0x10000000` |
| 不按页对齐小 BAR | 第二个 256 字节 BAR 与第一个共页 |
| 32 位 BAR 允许过 4 GB | 跨 4 GB 窗口的用例 |
| 放不下也放 | 1 GB BAR 拿到地址 |
| 不写 64 位 BAR 的高半 | 高半仍是垃圾值 |
| I/O BAR 也放置 | I/O BAR 有了地址 |
| 允许 hypervisor 自己的功能（ISA 桥） | `assign(0x0A)` 成功 |
| 不查 ECAM 页是否在别的 VM 窗口下 | `assign(0x38)` 成功 |
| 允许未放置的 BAR | 桥后的 `assign(0x100)` 成功 |
| 允许不足一页的 BAR | `assign(0x28)` 成功 |
| 不查 BAR 是否在窗口下 | `assign(0x18)` 成功 |
| 忽略 `iommu_assign` 失败 | 返回 0 且做了映射 |
| 忽略 BAR 映射失败 | 返回 0 |
| 未分配的 BDF 转给主机 | 读到 VM0 功能的 ID，写到达设备 |
| 不拦 0x100 以上 | 0x100 读到别名的 ID |
| 不拦 8 字节 | 8 字节读不是全 1 |
| 不拦不对齐 | 读到移位后的值 |
| 给每个 VM 注册 ECAM | 注册了两次 |

QEMU（`test-qemu-smmu`）：

| 变异 | 被谁抓到 |
|---|---|
| 未分配 BDF 的写转给主机 | VM0 报 `CHANGED`（BAR 被挪、解码被关） |
| 不注册 VM 的 ECAM 窗口 | VM1 第一次读 ECAM 就被 park，之后的行都没有 |
| 不映射 BAR | VM1 的 DMA 段全部缺失 |

## 已知缺口

- **没有 quiesce / 复位**：VM 复位或销毁时不关功能的解码与总线主控（x86 有 `quiet`）。销毁后 SMMU 已 detach（DMA 被 abort）、BAR 随
  Stage-2 拆掉，所以隔离不依赖它；同一静态槽重建时设备带着上一次的状态。arm64 今天没有带 PCI 功能的 VM 复位 / 销毁场景。
- **运行期 assign（HSM-009）与 DM 拉起的 VM 的 `--pt`**：arm64 的 `vm_arch_dev_assign` 仍只收平台设备；下一票。
- **Linux gate 的 SMMUv3 / PCI**：Linux gate 不开 `CONFIG_ARM_SMMUV3`，不扫描。
- **桥后的设备、I/O BAR、小于一页的 BAR、MSI / MSI-X、扩展配置空间、虚拟 BDF / 可重定位 BAR**：均未做（D4、D6、D7 的 `shortcut:`）。
- **`pci_ecam.c` 的总线越界判断**没有测试能触发（QEMU 上没有桥；host 测试不编这个文件）。
- 只在 QEMU（TCG）上验证。
