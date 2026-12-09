# HV-037：实时 VM 的直通 PCI 功能由 hypervisor 应答配置空间（Split Device Model）

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。约 1.5 小时完成，在时间盒内。
**Linear**：H-188（HV-037）。
**时间盒**：6 小时（2026-12-04 05:37 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：通用（`common/mm/iommu.c`：post-launched VM 的设备只记归属、不接域）+ AMD（`vm_x86.c`、`pci.c`）+ DM（`main.c`、x86 的
`launch.c`）。**端到端只在 AMD 上证明**（理由见 D1）；arm64 不改行为，只要编译通过、gate 照旧。Intel 无代码。
**ABI**：不变（1.10）。没有新调用、新字段：沿用 HSM-009 的 `HC_DEV_ASSIGN` / ioctl 26，只是 x86 上它对 DM 拉起的 VM 不再回 EINVAL。
**风险**：R3（隔离：VM 只能碰到分给它的功能的配置空间与 BAR；DMA 由 IOMMU 挡住）。

## 目标

直通给 DM 拉起的实时 VM2 的 PCI 功能，在 DM 退出后仍能用：这个功能的配置空间由 hypervisor 应答（x86：0xCF8/0xCFC），BAR 保持映射。
DM 用 Service VM 专属的 assign 调用把功能告诉 hypervisor，VM 销毁时功能被收回。

验收（`make test-x86-dm`）：实时 VM2 读到直通功能的配置 ID、对 BAR 寄存器读写；DM 退出（`left running`）后 VM2 仍能读配置空间和 BAR；
反例：非 Service VM 的 assign 被拒；未分配的 BDF 仍读全 1（实时 VM）/ 仍转发给 DM（非实时 VM，原路径不变）；VM 销毁释放功能。

## 现状（读代码核实）

| 项 | arm64 | x86（AMD） |
|---|---|---|
| hypervisor 的主机 PCI 枚举 | 无（hypervisor 不读设备树，也没有扫描 ECAM） | `pci.c` 启动扫描，`pci_pdevs[]` 记 BAR（固件 SeaBIOS 已放置） |
| 直通功能的配置空间模拟 | 无（`svm_smmu` 测试 profile 把 ECAM 页原样映射给 guest） | `pci_vdev.c`（HV-027/AMD）+ `vm_x86.c` 的 `cfg_port`：按 BDF 先认领，其余失败 → `x86_exit_pio` 转发给 DM 或读全 1 |
| BAR 放置 | 无固件放置 BAR（hypervisor 以 ELF 直接启动） | 固件放置，GPA = HPA 进 NPT（`map_bars`） |
| DMA 隔离 | 只有 `CONFIG_ARM_SMMUV3` 构建（Linux gate 不开） | AMD-Vi（`amd_iommu.c`）；但 Linux gate 用 `pc` 机型，没有 IOMMU |
| 运行期 assign（HSM-009） | 只收无 DMA 的平台设备（PL061） | 只收有静态直通表的静态 VM；DM 拉起的 VM 回 EINVAL（HSM-009 D5） |
| 实时 VM2（DM-013） | 设备树没有 `pcie@3f000000` | 静态 VM 的表，没有 PCI0、`pci=off`；`x86_io_forwards` 对它为 false |

x86 的 VM2 本来就注册了 `cfg_port`（它有看门狗，DM-017/AMD），实时 VM2 的 CF8/CFC 已经全部留在 hypervisor。所以 x86 上缺的只是：
允许把功能 assign 给 DM 拉起的 VM、它的 IOMMU 归属、以及 DM 给实时 VM2 一条 PCI0。

## 决定

### D1 选 AMD 做端到端，arm64 不做

架构师优先 arm64；但 arm64 上 PCI 直通给 VM2 完全不存在：要新写主机 ECAM 访问与枚举、BAR 放置（没有固件）、VM2 的 ECAM 陷入与
`pci_vdev` 的 ECAM 版本、设备树的 pcie 节点，而且 DMA 设备必须有 SMMUv3（Linux gate 的构建与 QEMU 机型都要改，SMMU 的 detach / unmap
路径在 QEMU 上从没跑过，HV-028/ARM 的已知缺口）。这远超 6 小时。AMD 上配置空间模拟、BAR 映射、IOMMU、按 BDF 的归属都已存在，
只差“DM 拉起的 VM”这一类目标。按票面的回退条款选 AMD，arm64 记为已知缺口。

### D2 复用 HSM-009 的调用，guest BDF = 主机 BDF，BAR GPA = HPA

不加新调用或字段：DM 在 CREATED（内存之后、装载之前）调 `HC_DEV_ASSIGN(vm, BDF)`。功能出现在 VM 总线的**主机 BDF** 上，BAR 按
**GPA = HPA** 映射——与静态直通、HSM-009 相同（Service VM 只点名，寄存器在哪由 hypervisor 自己知道）。DM 拥有 VM2 的拓扑，所以 DM
负责让出这个槽位；今天只有实时 VM2 接 `--pt`，它没有 DM 的 PCI 总线，自然不冲突（D5）。

ACRN 的 `ASSIGN_PCIDEV` 带 `virt_bdf`、guest BAR 地址和 INTx，由 DM 指定。这里不搬：可重定位的 BAR 和虚拟 BDF 要 `pci_vdev` 做 BAR
重映射（写 BAR → 改 NPT），超出本片；GPA = HPA 已经满足“BAR 保持 DM 拉起时的样子”。

### D3 `vm_arch_dev_assign`（x86）收 DM 拉起的 VM

- 条件从“静态 VM 且有静态直通表”放宽为“静态 VM 且有静态直通表，**或** post-launched VM”。两者都已注册 `cfg_port`：
  `vm_arch_devices_init` 现在对每个 post-launched 槽位也注册（今天的 VM2 因看门狗已经注册，行为不变；对非实时 VM，未认领的 BDF
  照旧返回失败 → 转发给 DM）。
- `pci.c` 的 `pt_one`：`ELATE` 只拦**静态表**点名 post-launched VM 的情况（启动时它的 RAM 未知）；运行期分配照常做 BAR 检查——
  不压在该槽位配置的 RAM 窗口、设备窗口、APIC 页上，不压在任何静态 VM 的后备 RAM 与其他功能的 BAR 上。
- 之后的步骤与 HSM-009 完全相同：`iommu_assign` → `map_bars` → 占 `vdevs` 空槽 → `pci_pt_log`。reset 静默、destroy 静默后
  `iommu_vm_release`、deassign 静默 + 拆 BAR + `iommu_release`，全是 HSM-009 已有路径。

### D4 IOMMU：DM 拉起的 VM 只记归属，设备保持被挡住（R3）

DM 拉起的 VM 的 RAM 是 Service VM 一页页给的（HSM 钉住用户页，ADR-0038），不是 `ram_pa` 连续区。把它镜像进域要：按页
`gpa2hpa` 遍历、4 KB 叶子塞满 AMD-Vi 的 32 页池（128 MB 需要 64 张以上的叶子表）、并让之后的 `MEM_REGION` 同步进域。
本片只要求配置空间和 BAR 可用，所以：

- `iommu_assign` 对 post-launched VM **只写归属表，不建域、不 attach**：设备留在启用 IOMMU 时设的“挡住”状态，DMA 一律被拒
  （与没分配的设备一样）。表里多一位 `attached`；`release_slot` 只对 attach 过的调 `iommu_arch_detach`（arch 从没检查过一个
  未 attach 的 id，例如 SMMUv3 流表只有 256 项）。
- 归属仍是唯一的：同一 BDF 第二次 assign 回 EBUSY，destroy 的 `iommu_vm_release` 释放它。
- 代码里 `shortcut:` 注释写明上限与触发条件：DM 拉起的 VM 的设备要做 DMA 时，用 `vm_memmap` 记录把 `MEM_REGION` 镜像进域。

隔离论证：配置空间只有 `vdevs[m]` 里的 BDF 由 `pci_vdev` 应答（命令寄存器只放行 Memory / Bus Master / INTx Disable，BAR 不能移动）；
BAR 只映射进被分配的 VM 的 NPT；DMA 被挡住；Service VM 自己没有这组端口（`pci=off`）也没有 BAR 的映射（HV-057）。

### D5 DM：`--rtvm --pt`，实时 VM2 有 PCI0

- `main.c`：`--pt` 以前只能跟 `--launch-test`；现在也能跟 `--kernel --rtvm`。`launch_create` 已在内存之后、START 之前 assign，失败则
  `launch_stop` 销毁（HSM-009 已有），不改。
- x86 `guest_load`：实时 VM 且有 `pt_dev` 时，不再退成静态 VM 的表——保留 PCI0（窗口 `0xC0000000–0xFEC00000`）与带 PCI 的默认命令行。
  实时 VM 的 CF8/CFC 不转发（DM-013 D3），所以 Linux 扫描总线时只看到 hypervisor 的两个功能：直通的 0:6.0 与看门狗 0:1e.0。
  副作用：带 `--pt` 的 x86 实时 VM2 也有了看门狗（DM-017/AMD D5 的缺口在这种配置下消失）。
- `shortcut:`（`main.c`）：只有实时 VM 接 `--pt`。非实时 VM 要 DM 的 PCI 总线让出该槽位；arm64 的设备树也不描述这个设备。
- DM 退出：实时 VM 留下（DM-013），功能随 VM 留下；VM 由 Service VM 销毁时功能被收回。

### D6 gate 机型：DM gate 换成 q35 + AMD-Vi + edu

QEMU 的 `pc` 机型不支持 `amd-iommu`（实测：“expects a dynamic sysbus device type for the machine”），而没有 IOMMU 就不能直通 DMA
设备（`iommu_assign` 拒绝）。所以 `make test-x86-dm` 改用 `-M q35 -m 2560M -device amd-iommu,pt=off -device edu,addr=6,dma_mask=0xffffffff`
（`run_x86_linux_test.PT_MACHINE`）。q35 在内存 ≥ 2.75 GB 时把 2 GB 以上搬到 4 GB 之上；板级布局最高到 `0x96000000`，2560 MB 全在
4 GB 以下。`make test-x86-linux` 不变（仍是 `pc`、3 GB）。

### D7 设计模式（GoF）检查

- **Chain of Responsibility（复用）**：`cfg_port` → `x86_exit_pio` 的“hypervisor 先认领、失败再给 DM、再退回空总线”。直通功能只是
  链头多认一个 BDF；实时 VM 没有第二环。
- **Bridge（复用）**：`vm_arch_dev_*` 与 `iommu_arch_*` 钩子不变，只是 x86 一侧多收一类 VM。
- **Proxy（复用）**：`pci_vdev` 就是主机配置空间的保护代理（过滤写、伪造探测大小）；没有新写第二个配置空间模拟器。
- **Null Object（放弃）**：给 DM 拉起的 VM 一个“空域”对象再 attach，需要 arch 在没有映射时也分配根表；直接不 attach 更少、更安全。
- **Strategy（放弃）**：按 VM 类型选域策略对象——只有两种，一个 `bool` 足够。

## 与参照的差异

| 参照 | 做法 | 这里 |
|---|---|---|
| ACRN Split Device Model（`dm/vpci/pci_pt.c`、`vdev_pt_ops`） | DM 的 `passthrough.c` 枚举、用 `ASSIGN_PCIDEV` 告诉 hypervisor `virt_bdf` / `phys_bdf` / BAR / INTx；hypervisor 的 vpci 应答配置空间，BAR 写触发 EPT 重映射；RTVM 的 vpci 全在 hypervisor | 同样由 hypervisor 应答，但 guest BDF = 主机 BDF、BAR GPA = HPA（D2），assign 只带 BDF；INTx 不在本片 |
| ACRN `iommu` 域 | Service VM 的 DM 在 assign 时把设备移进 User VM 的域，域镜像 EPT | DMA 挡住，域不建（D4） |
| Xen vPCI（`xen/drivers/vpci/`） | hypervisor 为 PVH dom0 / domU 拦截 ECAM / CF8，按寄存器注册 handler（header、MSI、MSI-X），BAR 写触发 p2m 改映射 | 结构相同（hypervisor 侧按 BDF 认领），但没有按寄存器的 handler 表：`pci_vdev` 的固定过滤足够；不做 MSI / MSI-X |

## 时序

```mermaid
sequenceDiagram
    participant DM as hyper-dm --rtvm --pt 0x30（VM0）
    participant HC as hypercall.c
    participant X as vm_x86.c
    participant I as iommu.c
    participant P as cfg_port / pci_vdev
    participant G as 实时 VM2
    DM->>HC: VM_CREATE、亲和、SET_MEMSEG
    DM->>HC: HC_DEV_ASSIGN(2, 0x30)
    HC->>X: vm_arch_dev_assign（VM2 CREATED）
    X->>X: pci_pt_dyn_check：post-launched，BAR 检查
    X->>I: iommu_assign：只记归属，不 attach（DMA 挡住）
    X->>X: map_bars（GPA = HPA）、vdevs 槽
    DM->>G: guest_load：PCI0、PCI 命令行；START
    G->>P: CF8 = 0:6.0，CFC 读写
    P-->>G: pci_vdev 应答（主机配置空间，过滤写）
    G->>G: BAR0 读写（NPT 直通）
    G->>P: 其他 BDF
    P-->>G: 失败 → 实时 VM 不转发 → 全 1
    Note over DM: SIGTERM：left running，DM 退出
    G->>P: 配置空间、BAR 照常
    G->>G: poweroff
    Note over HC: Service VM：pause、destroy
    HC->>X: vm_arch_dev_quiesce（关解码与总线主控）
    HC->>I: iommu_vm_release（归属释放）
```

```mermaid
classDiagram
    class iommu_c {
        table[8]: vm, dev, attached
        iommu_assign(m, dev)
        iommu_release(m, dev)
        iommu_vm_release(m)
    }
    class vm_x86_c {
        vdevs[NR_VMS][X86_PT_MAX]
        cf8[NR_VMS]
        vm_arch_dev_assign()
        vm_arch_dev_deassign()
        vm_arch_dev_quiesce()
        cfg_port()
    }
    class pci_c {
        pci_pdevs[]
        pci_pt_dyn_check()
    }
    class pci_vdev_c {
        pci_vdev_read()
        pci_vdev_write()
    }
    class io_fwd_c {
        x86_io_forwards()
    }
    vm_x86_c --> pci_c : 检查
    vm_x86_c --> iommu_c : 归属
    vm_x86_c --> pci_vdev_c : 认领的 BDF
    vm_x86_c ..> io_fwd_c : 未认领：非实时转发，实时读全 1
```

## 测试

- host（`make host-test`）：
  - `iommu_test` `test_post_launched`：post-launched VM 的 assign 不调任何 arch 钩子、RAM 为 0 也行；同一设备第二次、另一个 VM 都被拒；
    静态 VM 旁边照常建域；release 不 detach，最后一个清空域一次；释放后别的 VM 能拿。原来“post-launched 被拒”的断言改成未知
    `load_order` 被拒。
  - `x86_pci_test` `test_dyn_check`：post-launched VM 运行期分配通过、BAR 压在其 RAM 窗口上 EOVERLAP、它的静态表仍 ELATE。
  - `dm_x86_load_test`：实时 + `pt_dev` 时有 PCI0、命令行是 `X86_BOOT_PCI_CMDLINE`。
- AMD DM gate（`make test-x86-dm`，q35）：原有 VM2 段不变（DM 的 PCI 总线、virtio、看门狗、reboot、poweroff 都照旧，即“非实时 VM 的
  配置路径不变”）；之后新增一段：
  1. `hyper-dm --kernel ... --cpu_affinity 5,4 --rtvm --pt 0x30`；hypervisor 打印 `x86: PCI 0:6.0 1234:11e8 -> VM2` 与 BAR0。
  2. VM2：`lspci` 只有 `00:06.0 Class 00ff: 1234:11e8` 与 `00:1e.0 … i6300ESB timer`（其余 BDF 读全 1）；sysfs 的 BAR0 = 日志里的 HPA；
     `config` 前 4 字节 `11e81234`；BAR0 偏移 0 读 `0x10000ed`，偏移 4 写 x 读回 `~x`。
  3. VM2 里 `insmod hsm.ko; hsm_test 2 dev assign 2 0x30` → `rc -1`（EPERM：只有 Service VM 能 assign）。
  4. VM0：SIGTERM DM，退出码 0，日志有 `device 0x30 assigned` 与 `real-time, left running`。
  5. VM2：再读配置空间与 BAR（新值）——DM 已经不在。
  6. VM2 poweroff；VM0 pause、destroy（`PCI 0:6.0 quiesced`）；create、assign 0x30 → 0（destroy 已收回）、再 assign → -16（EBUSY，唯一主人）、
     deassign → 0、destroy。

## 结果

在 develop `18f3bc2`（vUART 4 KB 接收环）之上 rebase 后全部重跑：

| 检查 | 结果 | 关键证据 |
|---|---|---|
| `make host-test` | 0 | `iommu PASS (65)`、`x86_pci PASS (46)`、`dm_x86_load PASS (45)` |
| `make`、`make dm`、`make -s dm-x86` | 0 / 0 / 0 | 没有警告 |
| `make test-x86-dm`（q35，新 initramfs） | 0 | `HV-037/AMD: real-time VM2 --pt 0x30: lspci 00:06.0, 00:1e.0 only; 0:6.0 config 1234:11e8, BAR0 0xfea00000 (GPA = HPA) ID 0x10000ed and ~x, /init in 7 s; its own assign refused (EPERM); DM exit: vm2 real-time, left running, config and BAR still answer; destroyed, then assigned again 0 / EBUSY / deassigned 0`；`x86 DM PASS`。原有 VM2 段（DM 的 PCI 总线、virtio、看门狗、reboot、poweroff）照旧通过 |
| `make test` | 0 | ALL PASS；`service reported quiescence FAIL` 是故意的反向 oracle |
| `make test-linux`（新 initramfs） | 0 | `Linux XVM PASS`；DM-013/ARM、HSM-009/ARM 段不变 |
| `make test-x86` | 0 | 9 PASS（`pt.txt` 的 HSM-009 静态 VM 路径不变） |
| `make test-x86-linux`（新 initramfs） | 0 | `x86 Linux PASS`；DM-013/AMD 段（不带 `--pt` 的实时 VM2：`pci=off`、没有 PCI0）不变 |

hypervisor 日志：`x86: PCI 0:6.0 1234:11e8 -> VM2`、`x86:   BAR0 mem 0xfea00000 +0x100000`；销毁与 deassign 各一次
`[hv] SVM: VM2: PCI 0:6.0 quiesced`。

**变异**（各做一次，确认失败后还原，`git diff` 干净）：

| 变异 | 被谁抓到 |
|---|---|
| `iommu_assign` 对 post-launched VM 也 attach | `iommu_test`（日志多出 `A2:0x30`） |
| 对 post-launched VM 也建域（`iommu_arch_map`） | `iommu_test` |
| post-launched VM 仍被拒 | `iommu_test` |
| `release_slot` 无条件 detach | `iommu_test`（多出 `D:0x30`） |
| `attached` 恒为 true | `iommu_test` |
| `pt_one` 的 ELATE 对运行期分配也生效 | `x86_pci_test` |
| `pt_one` 永不 ELATE（静态表也放行） | `x86_pci_test` |
| DM：实时 VM 有 `pt_dev` 也给静态表 | `dm_x86_load_test` |
| `vm_arch_dev_assign` 不收 post-launched VM | `make test-x86-dm` 退出码 2：带 `--pt 0x30` 的实时 DM 建完 VM 后 assign 失败、自行销毁，`[vm2] x86 guest up` 超时（原有 VM2 段照常通过） |

**镜像**（合入时换到钉住的位置；bzImage 与 ARM Image 不变）：

| 文件 | sha256 | 变化 |
|---|---|---|
| x86 `hv-artifacts/h188/x86-img/initramfs.cpio.gz`（换到 `hv-artifacts/x86-linux-gate/`） | `f0ccd7c6ac48039d5e3d1ca755856fbaeb3bffb80ef09d7ecde32a3f3acdfbb1` | 只换 `/bin/hyper-dm` 与 `/guest/initramfs.cpio.gz` 里的 `/bin/hyper-dm`；按 `build.sh` 的 `pack` 重新打包 |
| ARM `hv-artifacts/h188/arm-img/initramfs.cpio.gz`（换到 `/tmp/initramfs.cpio.gz`） | `3a9d46e702bf274ae7236781a5fceb3f51f06fc6a5ffbd7c8ab3b5a4dd013a95` | 只换 `/hyper-dm`（`main.c` 的 `--pt` 规则） |

## 已知缺口

- **arm64**：没有 hypervisor 侧的 PCI（枚举、ECAM 陷入、BAR 放置）与 Linux gate 的 SMMUv3；`--rtvm --pt` 在 arm64 上只能给 HSM-009 的
  平台设备，设备树也不描述它（D1、D5）。
- **DMA**：DM 拉起的 VM 的设备 DMA 一律被挡住，域不镜像 `MEM_REGION`（D4 的 `shortcut:`）。
- **INTx / MSI**：DM 不为直通功能调 `SET_PTDEV_INTR`（x86 主机 INTx → GSI 要 ACPI `_PRT`，HSM-009 的缺口）；MSI 被 IOMMU 挡住。
- **非实时 VM 接 `--pt`**：DM 的 PCI 总线要让出槽位（D5 的 `shortcut:`）。
- **虚拟 BDF / 可重定位 BAR**（ACRN 的 `virt_bdf`）：未做（D2）。
- **BAR 与看门狗页的重叠**：`pt_one` 不检查 BAR 是否压在 `vwdt_base` 页上（静态直通同样没有）。
- 只在 QEMU（TCG）上验证。
