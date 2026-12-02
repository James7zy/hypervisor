# HV-028/AMD：AMD-Vi 后端

**状态**：完成，评审结果见下文。
**Linear**：H-272（父票 HV-028 / H-144）。**批次**：AMD-Passthrough 第三张。前置票：HV-028/通用（接口，ADR-0043）、XL-022（主机 PCI）。
**Intel 对应**：Intel-Passthrough 移植 ACRN 的 `vtd.c`，实现同样的 5 个钩子和 `x86_iommu_init`。**ARM 对应**：HV-028/ARM（SMMUv3）。

## 范围

| 做了 | 没做（理由） |
|---|---|
| IVRS：取第一个 IVHD（10h/11h/40h）的寄存器基址和 IOMMU 自己的 BDF；有第二个 IOMMU 或段号不为 0 时不启用 | 解析 IVHD 的设备项：设备表覆盖全部 65536 个 ID，用不着；别名见 ADR-0043 修订 |
| 65536 项设备表（2 MB），全部写成挡住后再启用 IOMMU；启用后清空 IOMMU 的缓存（`INVALIDATE_IOMMU_ALL`，不支持时逐项失效） | 中断重映射：已接上的设备的 MSI 一律中止（ADR-0043 修订） |
| 每 VM 一份 4 级 v1 I/O 页表，2 MB / 4 KB 叶子，自己的 32 页页池 | unmap / split / protect：域只会整体建立、整体拆除 |
| 命令缓冲：`INVALIDATE_DEVTAB_ENTRY`、`INVALIDATE_IOMMU_PAGES`、`COMPLETION_WAIT`；每批命令都等待完成 | 多个 IOMMU、ATS / PRI / PASID、v2 页表 |
| 事件日志：pCPU0 上 100 Hz 轮询；`IO_PAGE_FAULT` 交给 `iommu_fault`，其他事件直接打印 | MSI 中断、溢出后重启日志（`shortcut:` 注释） |
| `vm_arch_create` 最后调用 `x86_vm_pt_assign`：按直通表 `iommu_assign`，失败就销毁这个 VM | DM 驱动的直通 |
| `acpi_find_madt` 推广为 `acpi_find(sig)` | IVMD（固件要求的 unity 映射，如 USB legacy）：这类设备会被挡住，只影响功能，不影响隔离 |

模式：Bridge（ADR-0043 的编译期钩子）。后端放在 `arch/x86/svm/`，和 SVM 一起按 `X86=svm` 选择（ADR-0032：一个镜像只有一种 IOMMU）。
放弃的方案有两个：
- 把 I/O 页表并进 `npt.c` 的编辑器（Template Method，按格式提供 ops 表）。`npt.c` 的 `ponytail:` 注释约定“第三种格式出现时合并”，但 IOMMU 的域
  只需要整体映射、整体拆除和查询，并不是第三个完整的编辑器。约定的合并触发条件保持不变：Intel EPT 到来，或者第一个 bug 需要在两处同时修。
- 在 IOMMU 里再加一把锁：钩子已经由 `iommu.c` 的表锁串行化；轮询只读写事件日志的寄存器，不碰命令缓冲。

```mermaid
sequenceDiagram
    participant C as cpu_arch_init
    participant A as amd_iommu.c
    participant H as AMD-Vi 硬件
    participant V as vm_arch_create（svm.c）
    participant I as iommu.c
    C->>A: x86_iommu_init()（pci_scan 之后）
    A->>A: acpi_find("IVRS")，解析 IVHD
    A->>H: 65536 个挡住的 DTE、命令缓冲、事件日志，然后 Control = En | EvtLog | CmdBuf
    V->>I: x86_vm_pt_assign → iommu_assign(VM1, 00:04.0)
    I->>A: iommu_arch_map(VM1, 16 MB → 0x40200000, 2 MB)：一个 2 MB 叶子
    I->>A: iommu_arch_attach(VM1, 0x20)
    A->>H: DTE qword 3..1，然后 qword 0；INVALIDATE_DEVTAB_ENTRY、INVALIDATE_IOMMU_PAGES、COMPLETION_WAIT
    Note over H: 设备 DMA 按 VM1 的域翻译，窗口外被挡住
    H-->>A: 事件日志（pCPU0 每 10 ms 轮询）
    A->>I: iommu_fault(dev, addr, write)
```

## 测试

- `tests/host/amdvi_test.c`，38 条断言，覆盖：
  - I/O 页表：2 MB 叶子和 4 KB 叶子各自用几页表；查询结果包括页内偏移；窗口外查不到；
  - 映射拒绝：未对齐、长度为 0、超过 48 位、与已有映射重叠；
  - 第 4 级的另一个槽；拆除后只剩根页；页池耗尽后报错，拆除后页面全部归还；
  - DTE 的位布局，挡住的和接上的两种（接上的 DTE 中止 MSI），叶子带 FC；
  - IVRS：QEMU 的 10h + 11h、第二个 IOMMU、段 1、块长度错误、没有 IVHD；
  - 事件解码：RW 标志的两种取值。
- `make test-x86` 的 `pt.txt`（q35 + `amd-iommu,pt=off` + edu）：
  - 启动日志显示 AMD-Vi 已启用、全部请求方被挡住；
  - hypervisor 在任何 guest 运行前驱动 edu，做 3 次 DMA，结果是“VM1 RAM written; VM0 RAM untouched; outside blocked”：
    - 读和写都经 VM1 的域落到 VM1 的 RAM（不经翻译的话，GPA 0x11FF000 会落到 VM0 的 RAM）；
    - 写到窗口外 32 MB 处被挡住，那页内存没变；
    - VM1 交还设备后，再写同一个 GPA 被挡住，尽管前两次 DMA 已在 QEMU 的 IOTLB 里留下了翻译；之后设备重新分给 VM1；
    - root port 后面那个没分配的 edu 写 32 MB 被挡住；
    - 用到的内存都恢复原值；
  - 然后两个 VM 都跑完 `basic`。
  - 变异检查：把 detach 和 unmap_all 的页失效都去掉，“交还后被挡住”这一项会失败。只去掉 detach 的页失效不会失败：交还的是最后一个设备，`unmap_all`
    又失效了一次。
- `pt-absent.txt`（pc，没有 IVRS）：打印“AMD-Vi: none”，VM1 被拒绝。其余 x86 场景都在 pc 上运行，没有 IOMMU，行为不变。

**没有验证到的**：`IO_PAGE_FAULT` 的端到端上报。QEMU 9.2 在下一级表项为 0 时只拦截、不记事件，所以 gate 只能证明“被挡住”。上报路径中，事件解码由
host-test 覆盖，`iommu_fault` 由 HV-028/通用 的 host-test 覆盖；从轮询到打印这一段只能在真机上验证（[调试记录](../../debug/2026-12-02-qemu-amd-iommu-pt.md)）。

## 独立评审（关卡②，R3）

结论：changes requested，处理完再合入。格式和命令编码对照 Linux 6.12、QEMU 9.2.4 都没问题。

| 发现 | 处理 |
|---|---|
| M1 `COMPLETION_WAIT` 超时后照常返回（fail-open），调用方随后释放了 IOMMU 还可能在用的页表 | 超时就打印 `BUG` 并停机（ACRN 的 VT-d 同样断言） |
| M2 初始化假定 IOMMU 是干净的：固件或热重启留下的缓存和命令指针没有处理 | 启用前清零 CMDHEAD/CMDTAIL；启用后执行 `INVALIDATE_IOMMU_ALL`（EFR.IA）；不支持时逐项 `INVALIDATE_DEVTAB_ENTRY`，每 254 条等待一次 |
| M3 ADR 说 MSI 不受影响，这是错的：guest 能让设备对 0xFEExxxxx 做 DMA，发 NMI 让主机停机 | 已接上的 DTE 设 IV = 1、IntCtl = 00b，MSI 一律中止；被挡住的 DTE 保持 IV = 0（I/O APIC、HPET）；ADR 改写 |
| m4 自检结束时把内存清零，而不是恢复原值 | 保存后恢复 |
| m5 gate 没有证明“挡住的 DTE”和“detach 时的失效” | 自检加上未分配 edu 的 DMA，以及交还、再写、重新分配；做了变异检查 |
| m6 ADR 第 70 行与“重建后重新分配”矛盾 | 改写，并写明设备没有复位 |
| m7 事件日志项没有清零，也没处理类型为 0 的项 | 类型为 0 时停下，下一次轮询再读；读完的项清零 |
| n8 自检注释声称会上报 IO_PAGE_FAULT | 改正 |
| n9 契约表写的是“attach 用旧域” | 改正 |
| n10 叶子没有 FC 位 | 加上（同 Linux 的 `IOMMU_PTE_FC`） |
| n11 4 GB 以上的寄存器基址会在访问时出错，而不是被拒绝 | 初始化时拒绝 |
| n12 自检结束后 bus master 仍然打开 | 恢复命令寄存器 |
| n13 没有处理 IVMD | 写进“没做”一栏 |

## 门禁

见 Linear H-272 的收口评论。
