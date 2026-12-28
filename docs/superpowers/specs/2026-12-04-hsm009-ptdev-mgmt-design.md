# HSM-009：直通设备管理（运行期 assign / deassign）

**状态**：实现完成、自测通过，gate 与变异结果见“结果”，待关卡②（架构师）。
**Linear**：H-151（HSM-009）。
**架构覆盖**：通用（hypercall、生命周期、HSM、DM）+ ARM（平台 MMIO 设备）+ AMD（PCI，按 BDF）。Intel 无代码（钩子的 Intel 列见契约表）。
**风险**：R2（新 hypercall、新 arch 钩子、改 VM 销毁路径、ABI 升 minor）。arm64 Linux gate 的 initramfs 重建（`hsm.ko`、`/hsm_test`、`/hyper-dm`），Image 不变。

## 现状（核实过的复用点）

- **HV-027 MMIO / BAR 直通**：ARM 的 `vm_config.dev_win`（`stage2_build.c` 的 `dev_config_valid` 查跨 VM 独占，建表时恒等映射为
  Device-nGnRE）；AMD 的 `vm_config_arch.pt[]` + `pci_pt_check` + `x86_vm_pt_assign`（`iommu_assign` → BAR 按 GPA = HPA 进 NPT → INTx
  `ptdev_assign` → `vdevs[m][k]` 配置空间视图）。
- **HV-028 arch_iommu**：`common/mm/iommu.c` 的 requester → VM 表（8 项）就是 DMA 设备的**归属记录**；`iommu_assign` 只收静态 VM
  （域 = 配置的 RAM），`iommu_vm_release` 在 `vm_destroy` 里。
- **HV-048**：`destroy_locked` 依次 `vm_arch_destroy` → `iommu_vm_release` → `ptdev_release_vm`；`vm_reset` 保留绑定并重新 arm。
- **HSM-006**：`SET/RESET_PTDEV_INTR` → `HC_PTDEV_ASSIGN/RELEASE`，`common/irq/ptdev.c`。
- 两个 arch 都没有“运行期把一个设备交给 VM”的入口；ARM 的平台设备（无 DMA）没有任何运行期归属记录。

## 决定

### D1 ABI：一对调用、一对 ioctl，设备是一个 64 位 id

| 层 | 名字 | 值 |
|---|---|---|
| hypercall | `HC_DEV_ASSIGN` / `HC_DEV_DEASSIGN`（新模块 `HC_MOD_DEV 5`） | `0x0500` / `0x0501`，只限 Service VM |
| HSM ioctl | `HV_HSM_IOCTL_ASSIGN_DEVICE` / `DEASSIGN_DEVICE` | `_IOW('H', 26/27, struct hv_hsm_dev)` |
| uapi | `struct hv_hsm_dev { u32 vmid; u32 flags /* MBZ */; u64 dev; }` | 16 字节 |
| 版本 | hypervisor `HC_VERSION` 与 HSM 的 `HV_HSM_ABI_MINOR` | 1.6 → **1.7** |

参数：a1 = 目标 vmid（不能是调用者），a2 = 设备：**arm64 是 board 列出的平台设备的 MMIO 物理基址，x86 是 PCI BDF**（段 0，
`bus << 8 | dev << 3 | fn`）。错误码：

| 码 | 含义 |
|---|---|
| `EPERM` | 调用者不是 Service VM；或设备是 hypervisor 自己的（ARM：控制台 UART、GIC 2 MB 窗口、SMMUv3；x86：class 06xx 主桥 / ISA 桥 / PCI 桥——q35 的 0:1f.0 LPC 带着 COM1——以及 0806 IOMMU） |
| `ENODEV` | 没有这个 VM（vmid ≥ NR_VMS 或 ≥ 2^16），或没有这个设备；DEASSIGN：目标不持有它（运行期分配的） |
| `EBUSY` | 设备已有主人（某 VM 的静态配置，或另一次分配）；或没地方了（x86 槽满、Stage-2 页不够） |
| `EINVAL` | 目标是调用者，或目标不是 CREATED；或目标拿不了（x86：DM 拉起的 VM、没有 IOMMU、BAR 放不下）；HSM：flags 非 0 |

与 ACRN 的差异（ACRN 是 `ASSIGN_PCIDEV` 带 `acrn_pcidev`、`ASSIGN_MMIODEV` 带 `acrn_mmiodev`，各自带 BAR / 中断信息由 Service VM 填）：

| ACRN | 本工程 | 原因 |
|---|---|---|
| PCI / MMIO 两组 ioctl、Service VM 给 BAR 地址与中断 | 一组 ioctl，一个设备 id；BAR / 窗口由 hypervisor 的扫描或 board 表决定 | Service VM 不可信到能指定 HPA：设备的寄存器在哪由 hypervisor 自己知道，Service VM 只点名 |
| guest 的 BAR 可以被 DM 放到任意 GPA | GPA = HPA（与 HV-027 静态路径相同） | 复用 `map_bars` / `dev_win` 的检查；可重定位 BAR 留给 DM 的 PCI 模拟 |
| assign 带中断 | 中断仍走 `SET/RESET_PTDEV_INTR`（HSM-006） | 已有通路；x86 要 ACPI `_PRT` 才知道 INTx 到哪个 GSI（已知缺口） |
| VM 运行中可 assign（热插拔） | 只在 CREATED（START 之前） | 见 D4 |

### D2 设备标识与归属记录：复用，不建平行表

- **x86（PCI）**：设备 = 启动扫描的 `pci_pdevs[]` 里的 BDF。归属记录就是 `iommu.c` 的 requester 表——`iommu_assign` 对已被任何
  VM 持有的 requester 返回 -1，所以“另一个 VM 动态持有”自然是 `EBUSY`；静态表点名的设备由 `pci_pt_dyn_check` 先拒（`EBUSY`）。
  `pci_pt_check` 的单设备检查抽成 `pt_one`：静态（第 k 槽）与动态（k = `X86_PT_MAX`，任何静态表点名都算占用）走同一套
  ENODEV / EHYP / ETAKEN / ELATE / BAR 检查。新加 `PCI_PT_EHYP`：静态表点名 hypervisor 的设备同样被拒（之前没有这条检查）。
  运行期设备占 `vdevs[m][k]` 的空槽，配置空间视图、BAR 映射与静态设备完全相同。
- **ARM（平台 MMIO）**：board 新增 `BOARD_PT_MMIO_DEVS`（可运行期分配的设备，今天只有 PL061 `0x09030000`）与
  `BOARD_HYP_MMIO`（hypervisor 保留、回 EPERM 的范围）。新文件 `arch/arm64/guest/pt_mmio.c` 每个设备一个 owner 指针（`pt_lock`），
  与 `iommu.c` 的 requester → VM 表同形，只是给无 DMA 的设备用。设备在任一 VM 的 `dev_win` 里（静态配置）就永远 `EBUSY`。
  映射走 `vm_arch_mem_region(MAP, base, base, size, R|W|DEVICE)`——与 `dev_win` 同样的 GPA = HPA、Device-nGnRE、XN。
- **ARM 的 DMA 设备不在动态范围**：DMA 主设备需要 SMMU StreamID，只有静态 `pt_sid` 路径做；列表里只放无 DMA 的设备（已知缺口）。

### D3 回收与复位语义

```mermaid
sequenceDiagram
    participant S as Service VM（DM / hsm_test）
    participant H as hypercall.c（vm_lc_lock）
    participant L as vm_lifecycle
    participant A as arch：vm_arch_dev_*
    participant I as iommu.c / ptdev.c
    S->>H: HC_DEV_ASSIGN(vm, dev)
    H->>H: vm_arg_target；lc == CREATED？
    H->>A: vm_arch_dev_assign
    A->>I: x86：iommu_assign（归属 + 域）
    A->>A: 映射寄存器（GPA = HPA，设备内存）
    A-->>S: 0 / EPERM / ENODEV / EBUSY / EINVAL
    S->>H: HC_VM_START … 运行 …
    S->>L: HC_VM_RESET
    L->>A: vm_arch_dev_quiesce（保留设备）
    L->>I: ptdev_reset_vm（保留绑定）
    S->>L: HC_VM_DESTROY
    L->>A: vm_arch_dev_quiesce
    L->>A: vm_arch_destroy（Stage-2 / NPT 拆掉；ARM 清 owner）
    L->>I: iommu_vm_release（x86 的归属与域）
    L->>I: ptdev_release_vm（中断绑定）
```

- **DESTROY 回收全部**：BAR / 窗口随 Stage-2 / NPT 一起拆；x86 的归属与 IOMMU 域由已有的 `iommu_vm_release` 释放（先静默再
  detach，ADR-0043 的顺序）；ARM 的 owner 由 `vm_arch_destroy` 里的 `pt_mmio_vm_release` 清掉；中断绑定由 HV-048 的
  `ptdev_release_vm` 释放。顺序：`vm_arch_dev_quiesce` 在 `iommu_vm_release` 之前——设备先停 DMA，再离开域。
- **RESET 保留**（与 HV-048 保留中断绑定一致）：只 `vm_arch_dev_quiesce`。**x86**：命令寄存器关 I/O、Memory、Bus Master，
  开 INTx Disable，打印 `[hv] SVM: VMn: PCI b:d.f quiesced`。**ARM：没有**——平台设备没有 hypervisor 知道的复位，寄存器留着
  上一个 guest 的状态，下一个驱动自己初始化（写在 `pt_mmio.c` 里）。
- **没有 FLR**：q35 的 edu 没有 FLR / PM 能力（`shortcut:` 注释写明：设备带 DevCap bit 28 时再发 FLR）。ACPI `_RST` 也没有。
  2026-12-26 补：~~没有 FLR~~ 现在两种架构的静默都对 PCI function 做 FLR（PCIe，否则 AF），那条 `shortcut:` 已删；没有这两种复位的 function（如 edu）仍只静默，见[直通设备复位](2026-12-26-pt-device-reset-on-reboot.md)。
- **静态 VM 的 guest reboot（HV-047 `vm_restart`）** 是 destroy + create：运行期设备随之归还。
- **DEASSIGN**：只撤运行期分配的；静态配置的设备 `ENODEV`。x86 先静默、再拆 BAR、再 `iommu_release`；ARM 拆映射失败时
  `EBUSY` 且保留 owner（映射可能还在）。中断绑定不动——Service VM 先 `RESET_PTDEV_INTR`。
  2026-12-28 补：ARM 现在逐页撤，只撤仍是 GPA = HPA 的页；窗口有洞不再算失败，真正的 UNMAP 失败仍回 `EBUSY`。含 2 MB 块的窗口拆块要一个空闲表页（现在没有板子列这样的设备），见[缺口裁定](2026-12-28-hypercall-gaps.md)。

### D4 只在 CREATED 时改（不做热插拔）

STARTED（或 EMPTY）→ `EINVAL`。运行中的 guest 不会被告知设备出现 / 消失（没有热插拔通知通路），拆映射时 guest 可能正在访问，
DMA 可能在飞——都要 guest 配合的协议，本票不做。DM 的顺序是 create → 内存 → assign → 装载 → start。

### D5 x86 的范围

只给**有静态直通表的静态 VM**（它注册了配置端口，域是它配置的 RAM）。DM 拉起的 VM `EINVAL`：它的 0xCF8–0xCFF 归 DM，RAM 是
运行期 `MEM_REGION` 给的，IOMMU 域要镜像这些映射才行（ADR-0043 的已知缺口）。`vm_arch_devices_init` 改成按“静态表非空”注册
配置端口（之前是同一条件的另一种写法）。

### D6 模式检查（GoF）

不引入新模式。三个新钩子沿用 vm.h 的 Bridge（通用层只调钩子，arch 各自实现，链接期选择，与 iommu / ptdev 相同）。ARM 的 owner
表是 `iommu.c` requester 表的同形复刻（无 DMA 设备没有 IOMMU，不能直接复用那张表）。考虑过 Strategy（每类设备一个 ops 表）：
只有两种设备、各 arch 一种，函数指针表没有收益，放弃。

### D7 新钩子（`include/vm.h`，契约表登记）

| 钩子 | 调用方 | 锁 / 前置 | ARM | AMD | Intel |
|---|---|---|---|---|---|
| `vm_arch_dev_assign(m, dev)` | `hypercall.c` | 持目标的 `vm_lc_lock`，目标 CREATED | `pt_mmio.c`：board 表 + owner + Stage-2 MAP | `vm_x86.c`：`pci_pt_dyn_check` + `iommu_assign` + `map_bars` + vdev 槽 | 同 AMD（VT-d 域、EPT 映射；ACRN `assign_pcidev`） |
| `vm_arch_dev_deassign(m, dev)` | 同上 | 同上 | owner + Stage-2 UNMAP | 静默 + 拆 BAR + `iommu_release` | 同 AMD（ACRN `deassign_pcidev`） |
| `vm_arch_dev_quiesce(m)` | `vm_reset`、`destroy_locked` | 持 `vm_lc_lock` | 空 | 命令寄存器关解码与总线主控（2026-12-26 补：再做 FLR） | 同 AMD（+ FLR） |

## 测试

- **host**：`hypercall_test` `test_dev`（角色、自己、vmid、EMPTY / STARTED 不进 arch、四种 arch 码的映射、版本 1.7）；
  `vm_lifecycle_test`（reset 调一次 quiesce，destroy 在 `iommu_vm_release` 之前调）；新 `pt_mmio_test` 两个变体（未声明 / PL061 在
  `dev_win` 里）：EPERM 三类、ENODEV、映射参数、重复与他人 EBUSY、映射失败不留 owner、拆失败保留 owner、release 只清自己；
  `x86_pci_test` `test_dyn_check`（ENODEV / EHYP / ETAKEN 含自己的静态槽 / BAR 重叠 / ELATE，静态表点名 IOMMU 也 EHYP）；
  `vmmapi_test`（带设备的 stub 逐字对照汇编器）。
- **AMD gate**（`make test-x86` 的 q35 场景）：QEMU 多一个 edu 在 `0:6.0`（8 个设备）。`pt0`（Service VM）等 VM1 的 `pt1` 跑完
  停住，然后：STARTED 时 assign → EINVAL；pause、destroy；EMPTY → EINVAL；create；静态设备 0:4.0 assign → EBUSY、deassign →
  ENODEV；对自己 → EINVAL；VM 7 → ENODEV；AMD-Vi 0:1.0、LPC 0:1f.0 → EPERM；0:9.0 → ENODEV；未持有 deassign → ENODEV；
  assign → 0、再来 → EBUSY、deassign → 0、assign → 0；start。`pt1` 第二次运行看见 0:6.0，读它的识别寄存器、做 VM 内 DMA 往返、
  对自己背后的 HPA 做 DMA 被挡住。`pt0` 再 pause、destroy（两个设备都 `quiesced`）、create、assign 0:6.0 → 0（回收了）。
- **ARM gate**（`make test-linux`）：DM `--launch-test --pt 0x9030000` 两轮：每轮 create → 内存 → assign → stub guest 读 PL061 的
  PeripheralID0（`0x61`）写进报告字 → destroy；第二轮能 assign 就证明 destroy 回收了。之后 `hsm_test` 18 步：EMPTY / STARTED /
  自己 → EINVAL、VM 9 → ENODEV、PL011 / GICD / SMMUv3 → EPERM、`0x9040000` → ENODEV、未持有 deassign → ENODEV、assign / 重复
  EBUSY / deassign / assign、destroy、create、assign → 0。VM1 里 `hsm_test 1 dev assign` → EPERM。

## 已知缺口

- 运行期分配给 DM 拉起的 VM（x86）、ARM 的 DMA 平台设备、热插拔：见 D4、D5。
- 设备复位：x86 只关命令寄存器，ARM 没有；FLR / `_RST` 等设备有了再做。（2026-12-26 补：PCI function 的 FLR 已做，见[直通设备复位](2026-12-26-pt-device-reset-on-reboot.md)；ARM 平台设备与 `_RST` 仍没有。）
- 运行期设备的中断要 Service VM 另行 `SET_PTDEV_INTR`；x86 的 INTx → GSI 要 ACPI `_PRT`（`hc_ptdev_assign` 的 `ponytail:` 注释）。
- ARM 的 DM 若用 `MEM_REGION` 在同一 IPA 覆盖设备页，deassign 会拆掉 DM 的映射（DM 可信，未设防）。
  2026-12-28 补：不再拆。覆盖要先 UNMAP 设备页再 MAP；deassign 只撤仍是 GPA = HPA 的页，见[缺口裁定](2026-12-28-hypercall-gaps.md)。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 通过（`hypercall` 289、`vm_lifecycle` 404、`pt_mmio` 22 + 9、`x86_pci` 44 条断言） |
| `make` / `make dm` / `make -s dm-x86` / `make test-x86-stub` | 通过 |
| `make test` | rc 0，`ALL PASS`（第一次因 SVM `hcall.txt` 还是 1.6 失败，改期望后通过） |
| `make test-x86` | 9/9 PASS。第一次 `irq.txt` 失败（`x1=0x20000`，vIOAPIC 那一段；本票没碰），单独重跑两次都过，整套重跑 9/9：按已记录的 TCG 偶发处理 |
| `make test-linux`（新 initramfs） | `Linux XVM PASS` |
| `make test-x86-linux` / `make test-x86-dm` | `x86 Linux PASS` / `x86 DM PASS`（钉住的 x86 镜像，报告 1.6） |

证据行：

```
HSM-009/ARM: dm: vm2 device 0x9030000 assigned, dm: vm2 read 0x61 from its device at 0x9030fe0; destroyed and assigned again
HSM-009/ARM: 18 assign/deassign/lifecycle steps, refusals exact
x86: PCI: 8 devices
[hv] SVM HVC: done VM1 (x1=0x1000000010000ed)
[hv] SVM NPF: VM1 gpa=0xfe700000 ...            ← 第一轮：0:6.0 的 BAR 还没映射
[hv] SVM: VM1: PCI 0:4.0 quiesced
x86: PCI 0:6.0 1234:11e8 -> VM1
[hv] SVM: VM1: PCI 0:6.0 quiesced               ← deassign
[hv] SVM HVC: done VM1 (x1=0x2010000010000ed)   ← 第二轮：看见 0:6.0，DMA 正常且隔离
[hv] SVM HVC: done VM0 (x1=0xffffffff)
```

gate 侧变异（各跑一次后还原）：

| 变异 | 结果 |
|---|---|
| x86：`pci_pt_hyp` 恒假（不再拒 hypervisor 的设备） | `pt.txt` FAIL：`done VM0 (x1=0xd300ffffffff)`（0x100 / 0x200 EPERM 没来；AMD-Vi 占了 vdev 槽，后面的 0:6.0 也拿不到） |
| x86：deassign 不 `iommu_release` | `pt.txt` FAIL：`done VM0 (x1=0x8000ffffffff)`（收回后再 assign 被拒） |
| ARM：`vm_arch_destroy` 不 `pt_mmio_vm_release` | `test-linux` FAIL：第二轮 `dm: vm2 device 0x9030000: Device or resource busy` |

镜像：arm64 initramfs 由钉住的 `2879057d…` 解开，换 `/hsm.ko`（对 `../linux-build-gpio` 的 `O=` 树重编，vermagic
`6.12.103-hv+ SMP mod_unload aarch64`）、`/hsm_test`、`/hyper-dm`，按 `find . | sort | cpio -o -H newc | gzip -9n` 打包到
`~/Music/virtual/h151-gate/initramfs.cpio.gz`（`d21903b4…`，`tests/linux-gate.sha256` 第 2 行）。Image 不变。合入时按
linux-gate 的换镜像步骤替换 `/tmp/initramfs.cpio.gz`。x86 镜像不变。
