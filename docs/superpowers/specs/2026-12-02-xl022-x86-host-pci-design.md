# XL-022：x86 主机 PCI 枚举与直通设备表

**状态**：完成，评审结果见下文。
**Linear**：H-271。**批次**：AMD-Passthrough，第二张票（前一张是 HV-028/通用，后面是 HV-028/AMD、HV-027/AMD、HV-019/AMD）。
**架构覆盖**：AMD、Intel 共用（`arch/x86/common`，不依赖 SVM 或 VMX）。ARM 直通的是设备树里的平台设备，没有 PCI 枚举，对应的是 HV-027/ARM 的配置。

## 目标

hypervisor 要知道主机上有哪些 PCI 设备，以及静态配置把哪个设备分给了哪个 VM。后面三张票都从这里取数据：
- AMD-Vi 按 BDF 建 DTE；
- BAR 直通需要 BAR 的地址和大小；
- 中断直通需要中断引脚和配置的 GSI。

## 范围

| 做了 | 没做（理由） |
|---|---|
| 配置机制一（0xCF8/0xCFC）读写，持 `cfg_lock` | ECAM / MCFG：配置空间 0x100 以上暂时用不到（AER、SR-IOV 都不在本批） |
| 启动时扫描总线 0 和桥后的总线（深度上限 8），记录 BDF、ID、引脚、6 个 BAR | 热插拔、SR-IOV |
| BAR 取大小：写全 1 读回；读写期间关闭设备的解码，host bridge 除外 | 给 BAR 重新分配地址：沿用固件分配的地址 |
| `vm_config_arch.pt[2]`：`{bdf, gsi}`，BDF 0 表示空项 | 检查 GSI：GSI 由 HV-019/AMD 使用，也由它检查 |
| 建 VM 时检查：设备存在、只分给一个 VM、内存 BAR 已由固件放置、BAR 不与该 VM 的 RAM、设备窗口或 APIC 页重叠、不是 post-launched VM | 真正的 BAR 映射（HV-027/AMD）、DMA 隔离（HV-028/AMD） |
| q35 测试配置 `svm_x86_pt`：VM1 拿到 edu；同一镜像在 `pc` 上运行时没有 edu，VM1 被拒绝 | DM 驱动的直通（ACRN 的 `ASSIGN_PCIDEV`） |

## 设计

```mermaid
sequenceDiagram
    participant B as cpu_arch_init（启动 pCPU）
    participant P as common/pci.c
    participant L as vm_create → vm_arch_create
    participant X as x86_vm_boot_prepare（common/vm_x86.c）
    B->>P: pci_scan()：在 x86_virt_cpu_init 之后、建任何 VM 之前
    P-->>B: pci_pdevs[]，打印 "x86: PCI: N devices"
    L->>X: 每次建 VM（包括 destroy 之后重建）
    X->>P: pci_pt_check(vm_configs, id, pci_pdevs)
    alt 通过
        X->>P: pci_pt_log：打印设备、BAR、归属的 VM
    else 不存在 / 重复 / 重叠 / post-launched
        X-->>L: -1，VM 保持 OFF（与其他建 VM 失败的路径相同）
    end
```

几项取舍：
- **检查放在 `x86_vm_boot_prepare`**：建 VM 时的 x86 配置检查本来就在这里，AMD 和 Intel 后端都要调用它（见架构文档 §8.1）。不另加钩子。
- **重叠检查按 GPA = HPA 进行**：HV-027/AMD 会按 BAR 的主机物理地址原样映射给 guest（与 ACRN 预启动 VM 的做法不同：ACRN 给 guest 的是虚拟 BAR）。这样做最简单，guest 用固件分配的地址直接访问；代价是 guest 的 RAM 窗口和设备窗口不能落在 BAR 上，这个代价正好由本票的检查承担。如果 HV-027 改用虚拟 BAR，这条检查也跟着改。
- **重复分配时两边都拒绝**：两个 VM 都列了同一个设备，是配置错误，不按顺序“先到先得”。同一 VM 列两次同样拒绝。
- **扫描打印的是摘要**：只打印设备总数，被分配的设备在分给 VM 时才详细打印，避免每次启动刷出整棵设备树。
- **模式**：没有新的结构。`pci_pt_check` 是一个纯函数，配置表和设备表都通过参数传入，因此 host-test 能直接调用。没有引入 ops 表或 Registry（设备表就是一个数组）。

## 测试

- `tests/host/x86_pci_test.c`，25 条断言：
  - `pci_bar_size`：32 位 1 MB、64 位 16 KB 与 4 GB、io 的 32 位与 16 位译码、未实现的 BAR；
  - `pci_pt_check`：空表、通过；io BAR 不参与重叠；不存在；两个 VM 重复、同一 VM 重复；与 RAM 重叠、边界相接；与本 VM 设备窗口重叠；其他 VM 的窗口不算；固件没放置的内存 BAR；与 I/O APIC、LAPIC 页重叠；post-launched 有表时拒绝、无表时通过。
- `make test-x86` 新增两个场景，使用同一个 `svm_x86_pt` 镜像：
  - `pt.txt`：`-M q35`，加 AMD-Vi、0:4.0 的 edu，以及挂在 root port 后面的第二个 edu。扫描到 7 个设备，说明桥后递归和 1f.x 多功能设备都走到了。日志打印 `0:4.0 1234:11e8 -> VM1` 和 1 MB 的 BAR0（不比较 BAR 地址，那是固件选的），两个 VM 都跑完 `basic`；
  - `pt-absent.txt`：`-M pc`，没有 edu。VM1 被拒绝（`ENODEV`），也不会被启动。VM0 的 `basic` 在 HLT 处等不到对方，这是 guest 本身的写法，所以这个场景不检查 VM0。
- 已有场景不变：`run_x86_test.sh` 默认仍是 `-M pc`，不加设备。

## 独立评审（关卡②，R2）

结论：approve with changes。HV-027 按 GPA = HPA 映射之后，这条检查就成为隔离边界（R3），届时由 HV-027 的评审再看一遍。

| 发现 | 处理 |
|---|---|
| M1 固件没放置的内存 BAR（基址 0、大小非 0）能通过检查，将来会把主机低端内存映射给 guest | 拒绝，新错误码 `PCI_PT_EUNSET`，加了用例 |
| m1 桥后递归和多功能设备的逻辑没有测试 | q35 场景加 root port 后的第二个 edu，断言设备数 7 |
| m2 设备表满时不报 | 扫描时打印一次“table full” |
| m3 重叠检查只看 RAM 和设备窗口 | 加上 vLAPIC、vIOAPIC 页（复用 `vlapic_overlaps` / `vioapic_overlaps`）。Service VM 的 io_req 页和 DM 注册的 MMIO 记为已知缺口，交给 HV-027/AMD |
| m4 期望文件写死了固件选的 BAR 地址 | 只比较前缀和大小 |
| m5 IOMMU 票需要的信息不全 | 记为 HV-028/AMD 的已知缺口：PCIe 转 PCI 桥后的设备用桥的请求方 ID（需要记录父桥或别名）；IOMMU 自己的 PCI 功能不能被直通；不能假定 `pci_pdevs` 是完整的，未知请求方一律挡住 |
| n1 槽 5 的 64 位 BAR 是非法的 | 按 32 位取大小 |
| n2 / n3 注释位置不对、过期 | 已改 |
| n4 检查读的是 `vm_configs[id]`，函数其余部分用的是 `m->config` | 两者不一致时拒绝 |
| n5 配置被拒绝时，启动日志写的是“BUG: arch init failed” | 不改：已有行为，所有建 VM 失败的路径都走这里 |
| n6 `cfg_lock` 不关中断，BAR 取大小也不是原子的 | 加 `shortcut:` 注释：只在启动时扫描；运行期调用方需要 irqsave，并在整个写、读、恢复过程中持锁 |

## 门禁

见 Linear H-271 的收口评论。
