# HV-028/Intel：VT-d 后端与 Intel-Passthrough 收口

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。
**Linear**：H-319（HV-028/Intel）；AMD 对应 H-272（[HV-028/AMD spec](2026-12-02-hv028-amd-vi-design.md)）。
**时间盒**：8 小时（2026-12-04 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：Intel（`hypervisor/arch/x86/vmx/`，只在 `X86=vmx` 时链接）。AMD、arm64、`common/mm/iommu.c` 不改。
**ABI**：不变。**风险**：R3（DMA 隔离、IOTLB 失效）。

## 目标

- VT-d 后端实现 ADR-0043 的接缝（`x86_iommu_init`、`iommu_arch_present / map / unmap_all / attach / detach`），语义同 AMD-Vi：
  设备默认被挡住；分配时接到所属 VM 的域；释放时挡回；DM 拉起的 VM“只记归属、不接”（`iommu.c` 的规则，本票不动）。
- ACPI DMAR 解析（DRHD 与其 device scope）、根表 / 上下文表、二级页表、失效、fault 记录上报。
- `make test-x86 X86=vmx` 加跑 `vmx-pt`（q35 + `intel-iommu` + edu）与 `vmx-pt-absent`（pc）。
- host-test：DMAR 解析、上下文表项、二级页表项格式、fault 记录解码。

不在范围：中断重映射、posted interrupt、ATS / PRI / PASID、scalable 模式、多个 DRHD、真机。

## 决定

### D1 二级页表：复用 `svm/npt.c` 的 walker，新增 `vtd_fmt`

VT-d legacy 模式的二级页表项（VT-d spec 4.1 §9.8）：位 0 R、位 1 W、位 7 PS（2 MB 叶子）、位 2–6 在 legacy 模式下忽略、位 11 SNP
（需要 ECAP.SC）。和 EPT 一样，“位 0 = 存在”“位 7 = 大页”“表项 0x7”这些 walker 的判断都成立。所以 `vtd_fmt` 只是一份数据
（HV-046/Intel 的 Strategy）：`leaf = R`、`attrs = w = W`、没有类型字段，`npt_map / npt_teardown / npt_lookup` 原样使用，
不新增 walker 代码。

放弃：
- **共用 VM 的 EPT 作二级页表**（ACRN `create_iommu_domain(vm_id, eptp, 48)`）：ADR-0043 已拒绝，EPT 里还有 io_req 页、BAR、APIC 页，
  而且 EPT 的编辑没有接 IOTLB 失效。
- **AMD-Vi 那样单独一份格式代码**（`amdvi_tbl.c` 的 map / teardown / lookup）：AMD 的 v1 页表有 NextLevel 字段，格式真的不同；VT-d 和 EPT 同形，没有理由再写一份。

只支持 4 级表（48 位，CAP.SAGAW 位 2）和 2 MB 叶子（CAP.SLLPS 位 0），与 ACRN 的下限相同（ACRN 还要求 1 GB 页、IR、EIM）。
QEMU 9.2 的 `intel-iommu` 默认 `aw-bits=39`（只有 3 级），所以 gate 用 `aw-bits=48`。

### D2 失效：队列失效（QI），每个钩子一次全局失效

选 QI 不选寄存器失效：ACRN 只用 QI；寄存器失效在 scalable 模式下不可用，较新的单元也不保证提供；以后做中断重映射时 IEC 失效只能走 QI。
形状与 `amd_iommu.c` 的命令环相同：256 项（4 KB）的队列，写尾指针提交，每批以带 status write 的 wait 描述符结束、自旋等待；
等不到就打印 `BUG` 并停机（同 AMD-Vi 评审 M1 的结论：返回会让调用方释放单元仍可能在走的表）。

每个钩子（attach、detach、unmap_all，以及初始化）都发 **全局** 上下文缓存失效 + 全局 IOTLB 失效（带 DR / DW 排空）+ wait。
钩子只在 VM 创建、销毁和运行期分配时执行，全局失效的代价可以忽略；换来不必区分 CM = 0 / 1 下“不存在 → 存在”的失效规则，
也不必按设备 / 域选粒度。这与 AMD-Vi 的按设备 + 按域失效不同，但语义更宽，不会漏。

### D3 默认挡住：所有根表项存在，上下文表全零

1 MB 的静态上下文表（256 条总线各一张），初始化时 256 个根表项都指向各自总线的上下文表，上下文表项全为 0（P = 0）：
任何请求方的 DMA 都产生 “context entry not present” fault，被挡住。之后才 `SRTP`、开 QI、全局失效、最后开 `TE`。
与 AMD-Vi 的 2 MB 静态设备表同形，不需要按总线分配。attach 先写高 64 位（AW、DID）再写低 64 位（P、TT = 0、表根）；
detach 先清 P。每次写都 `clflush` 对应缓存行。

固件可能留下 TE / QIE / IRE 开着：初始化先按 GSTS 建 GCMD 影子（去掉一次性位，ACRN 的 `0x96FFFFFF`），依次关掉再改表。

### D4 DMAR 与 device scope：一个 DRHD，覆盖所有可能分给 guest 的功能

QEMU 9.2 的 q35 DMAR **不置 INCLUDE_PCI_ALL**，而是逐个列出 device scope（实测：I/O APIC、0:4.0、根端口 0:5.0 的层级（type 2）、
0:6.0、0:1f.0/2/3；主桥 0:0.0 不在内）。不在任何 DRHD 范围内的设备不经翻译，可以访问全部内存，所以：

- `vtd_dmar_parse` 只接受一个 DRHD（段 0），记下 INCLUDE_PCI_ALL 或它的 PCI scope（type 1 功能、type 2 桥及其下所有总线）；
  第二个 DRHD、多跳路径、超过 32 项都拒绝（不启用 VT-d，没有直通）。
  > **2026-12-16 修订**：多跳路径不再拒绝，按 VT-d 8.3.1 逐跳读桥解析；解析不了的功能或桥 scope 跳过，见 [VT-d 根端口 spec](2026-12-16-vtd-bridge-pt.md)。
- 初始化时检查 `pci_scan` 找到的每个功能：除了 `pci_pt_hyp` 的（桥、IOMMU，永远不会分给 guest），都必须在 scope 内，
  否则整个单元不启用。这样 `iommu_arch_present` 为真时，“没接上的请求方都被挡住”对所有可能被 guest 拥有的设备成立，
  包括 DM 拉起的 VM 只记归属的设备。

放弃：按设备在 attach 时检查 scope——DM 拉起的 VM 不调用 `iommu_arch_attach`，它的设备若在 scope 外会不经翻译做 DMA。

RMRR（固件要求的 identity 映射，如 USB legacy、核显）不处理：这类设备分给 guest 后会被挡住，只影响功能，不影响隔离（同 AMD 的 IVMD）。

### D5 缓存一致性：一律 clflush

ECAP.C = 0 的单元不嗅探页表访问（QEMU 不报 C，很多客户端单元也是 0）。根表 / 上下文表的修改按行 `clflush`，`map` 之后对整个页池
`clflush`（32 页，2048 行），最后 `mfence`。不看 ECAP.C：clflush 对一致的单元无害，少一个分支。

### D6 fault 上报：100 Hz 轮询 fault 记录寄存器

FECTL 置 IM（不用 fault 事件 MSI），pCPU0 的 `hv_timer` 每 10 ms：FSTS.PPF 置位时按 FRI 读 128 位记录，`vtd_fault_decode`
（F、T（1 = 读）、原因、源 ID、地址），写 1 清 F，交给 `iommu_fault`；PFO 置位时打印一次并清掉。与 AMD-Vi 的事件日志轮询同形。
不同于 AMD-Vi：QEMU 的 VT-d 对“上下文不存在”和“二级表项不存在”都会记录 fault，所以 gate 能端到端证明上报路径
（AMD 上只能证明“被挡住”）。

### D7 MSI：已知缺口（没有中断重映射）

ADR-0043 要求“分给 VM 的设备不能发 MSI”。AMD-Vi 用 DTE 的 IV = 1、IntCtl = 00b 做到；VT-d 上对 0xFEExxxxx 的写是中断请求，
不经二级页表，只有中断重映射能拦住（开 IR、给 guest 的请求方不设有效 IRTE、关 CFI）。IR 明确不在本票范围，所以 VT-d 上
**guest 可以让自己的设备向任意 pCPU 发任意中断（包括 NMI）**。代码里有 `shortcut:` 注释，ADR-0043 加了修订说明。
gate 的 edu 不发 MSI，看不到这一条。在不可信 guest 拿到直通设备的 VT-d 主机上运行之前必须先做 IR。

**2026-12-04 修订**：已由 [HV-028/Intel-IR](2026-12-04-hv028-intel-ir-design.md) 关闭（IR 开启、CFI 清零、直通设备的 MSI 被挡并上报）；
本 spec 里 `intremap=off` 的 gate 参数随之改为 `intremap=on` 加 `kernel-irqchip=split`。

### D8 GoF 检查

- 复用：**Bridge**（ADR-0043 的编译期钩子，`iommu.c` 管归属与顺序，`vtd.c` 管表）；**Strategy**（数据形式，`struct npt_fmt`）——
  `vtd_fmt` 是 NPT、EPT 之后的第三个格式。
- 复用形状：`amd_iommu.c` 的“静态请求方表 + 页池域 + 命令环 + 自旋等待 + 定时器轮询事件”整体结构，逐个钩子对应。
- 放弃：
  - 运行期 ops 表（Strategy 的函数指针形式）选 IOMMU：ADR-0032 / 0043 定了编译期选择，一个镜像只有一种 IOMMU。
  - 为 VT-d 单写一个 Template Method 式页表编辑器：差异只是位，数据就够（同 HV-046/Intel D6）。
  - 在 `vtd.c` 里再加锁：钩子已由 `iommu.c` 的表锁串行化，轮询只碰 fault 寄存器。

### D10 `make test-x86-dm X86=vmx` 跑完 HV-037

H-318 让 VMX 的 DM gate 在 pc 上跑到 VM2 关机，在 HV-037（实时 VM2 直通 edu 0:6.0）之前停下（`ponytail:` 注释，因为没有 VT-d）。
本票去掉这个提前返回：`run_x86_linux_test.qemu_argv(pt=True, vmx=True)` 用 q35 + `intel-iommu,aw-bits=48,intremap=off`
代替 `amd-iommu,pt=off`，其余机器参数（2560M、edu 0:6.0）不变，DM gate 在两个后端上跑同一套检查。

### D9 C 编码规范（ACRN 指南，develop 477fd89 起）

新的 hypervisor 文件 `vtd.c`、`vtd_tbl.c/.h` 按指南写（host 测试 `vtd_test.c` 跟随 `tests/host/` 的现有写法）：循环与分支体一律加花括号（C-ST-02）、除一行访问器外单一 return
（C-CU-02）、`else if` 链以带注释的 `else` 结束（C-ST-04）、无符号常量带 `U`（C-TY-29）、移位与比较加括号（C-EP-05）、
魔数写成具名宏（C-EP-22）、函数指针参数以 `_fn` 结尾（C-NC-07）。有意不遵守的：
- C-CS-03 / 04（Tab 缩进）：仓库全部 C 源码用 4 个空格，新文件跟随仓库，不在同一目录里混用两种缩进。
- C-CS-18（doxygen 注释）：仓库的接口注释是普通块注释（`iommu.h`、`npt.h`），跟随仓库。
- C-TY-16 / 17（指针与整数互转）：hypervisor 是恒等映射，页表、队列、状态字的物理地址就是指针值，硬件要的正是这个整数。
- C-LE-01 内联汇编（`clflush`、`mfence`、`pause`）是指南允许的。
- 一行访问器（`rd32` / `wr64` / `pa` / `domid`）保留单行写法，与 `amd_iommu.c` 一致。

## 与参照的差异

- **ACRN `arch/x86/vtd.c`**：同为 legacy 模式、QI、全局失效用于启用阶段；ACRN 以 EPT 作二级页表（这里单独建表，D1），
  按设备 / 域失效（这里一律全局），fault 用 MSI 中断（这里轮询），要求 IR、EIM、1 GB 页（这里不要求，IR 是缺口）；
  ACRN 支持多个 DRHD 和多跳 scope（这里只支持一个 DRHD、一跳路径，D4），并有 `ignore` 单元（核显）的概念。
- **Linux `intel-iommu`**：每个设备按 RMRR 建 identity 映射、支持 scalable 模式、PASID、SVA，flush 按 domain / page 并有 batched
  flush；`CAP.RWBF` 的单元做 write-buffer flush。这里拒绝 RWBF 单元（2010 年前的芯片组）。
- **Xen `drivers/passthrough/vtd/`**：`iommu_hwdom_strict` 时 Dom0 也走翻译；Xen 用 QI，fault 用中断，带 `iommu_intremap`。
  这里没有 Service VM 的 DMA 翻译（与 AMD-Vi 相同：Service VM 不拥有直通设备）。

## 时序

```mermaid
sequenceDiagram
    participant C as cpu_arch_init
    participant D as vtd.c
    participant T as vtd_tbl.c
    participant H as VT-d 单元
    participant V as vm_arch_create（vmx.c）
    participant I as iommu.c
    participant W as svm/npt.c
    C->>D: x86_iommu_init()（pci_scan 之后）
    D->>T: vtd_dmar_parse(DMAR) → base、scope
    D->>T: vtd_drhd_covers(每个可分配的功能)
    D->>H: 读 CAP / ECAP；关 TE / QIE / IRE
    D->>D: 256 个根表项 → 全零上下文表，clflush
    D->>H: FECTL.IM；RTADDR + SRTP；IQA、IQT = 0、QIE
    D->>H: 全局上下文 / IOTLB 失效 + wait；TE
    V->>I: x86_vm_pt_assign → iommu_assign(VM1, 0:4.0)
    I->>D: iommu_arch_map(VM1, 16 MB → 0x40200000, 2 MB)
    D->>W: npt_map(&vtd_fmt, ...)：一个 2 MB 叶子（R W PS）
    D->>D: clflush 页池
    I->>D: iommu_arch_attach(VM1, 0x20)
    D->>D: 上下文表项 hi（AW 48、DID 2），再 lo（P、表根），clflush
    D->>H: 全局失效 + wait
    Note over H: 0:4.0 的 DMA 按 VM1 的域翻译，窗口外 fault
    H-->>D: fault 记录（pCPU0 每 10 ms 轮询）
    D->>I: iommu_fault(sid, addr, write)
```

```mermaid
classDiagram
    direction LR
    class iommu_h["iommu.h（ADR-0043 接缝）"] {
        iommu_arch_present()
        iommu_arch_map(m, gpa, pa, len)
        iommu_arch_unmap_all(m)
        iommu_arch_attach(m, dev)
        iommu_arch_detach(dev)
        iommu_fault(dev, addr, write)
    }
    class iommu_c["common/mm/iommu.c"] {
        归属表、先 map 后 attach、DM VM 只记归属
    }
    class vtd_c["vmx/vtd.c"] {
        root_tbl / ctx_tbl（静态）
        queue、qi_stat
        pool、roots[NR_VMS]
        x86_iommu_init()
        inval_all()
        fault_drain()
    }
    class vtd_tbl["vmx/vtd_tbl.c"] {
        vtd_fmt
        vtd_ctx_attach()
        vtd_dmar_parse() / vtd_drhd_covers()
        vtd_fault_decode()
    }
    class npt_c["svm/npt.c（walker）"] {
        npt_map / npt_teardown / npt_lookup
    }
    class npt_fmt["struct npt_fmt"]
    class amd["svm/amd_iommu.c（X86=svm）"]
    iommu_c --> iommu_h
    vtd_c ..|> iommu_h
    amd ..|> iommu_h
    vtd_c --> vtd_tbl
    vtd_c --> npt_c : &vtd_fmt
    vtd_tbl ..|> npt_fmt : vtd_fmt
```

## 测试

- host-test `vtd_test`（新，`vtd_tbl.c` + `npt.c` + `pgpool.c`）：二级表的 2 MB 叶子（R W PS）、表项 0x7、4 KB 叶子、只读叶子、
  拒绝 EPT 的 X 位、teardown 归还；上下文表项（P、表根、AW、DID，表根低位不进表项）；DMAR（QEMU 9.2 的形状：scope 解析、
  覆盖判定含桥下总线、INCLUDE_PCI_ALL、段 1、第二个 DRHD、过短、越界、两跳路径、scope 越出 DRHD、基址 0、没有 DRHD）；
  fault 记录（写、读、空记录）。
- `make test-x86 X86=vmx` 的 `vmx-pt`（q35，`-device intel-iommu,aw-bits=48,intremap=off`，edu 0:4.0 给 VM1，根端口后一个
  未分配的 edu，0:6.0 运行期分配）：与 AMD 的 `pt.txt` 逐行对应——VT-d 启用、hypervisor 自检 3 次 DMA（VM1 RAM 写入、VM0 RAM 未动、
  窗口外被挡）、释放后被挡再重新分配、未分配设备被挡、INTx 经 ptdev 到 VM1；pt0 / pt1 的全部检查（BAR 不陷入、DMA 只进 VM1、
  越界 DMA 被挡、INTx 两次到达）。另加 VT-d 才有的一行：fault 上报 `IOMMU: DMA blocked: dev 0x20 (VM1) write 0x2000000`。
  与 `pt.txt` 的差别：PCI 设备数 7（VT-d 不是 PCI 功能），`VMX` 前缀；pt0 的 0:1.0 检查在 VT-d 上期望 ENODEV（`-DVTD`）。
- `vmx-pt-absent`（pc，没有 DMAR）：`VT-d: none`，VM1 被拒绝。
- KVM 约束（记录）：`intremap=on` 时 QEMU 要求 `kernel-irqchip=split`，这里 `intremap=off`；`caching-mode` 只有 VFIO 需要，不加；
  `-device intel-iommu` 放在所有 PCI 设备之前。

## 结果

最终 HEAD 在 develop 7b76ce5 之上，QEMU 都在 flock 下，日志在 `hv-artifacts/h319/`（`gates2/` 是最终一轮，`gates/` 是 rebase 前一轮）。

| gate | rc | 证据 |
|---|---|---|
| `make host-test` | 0 | 75 个 PASS 行，含 `vtd PASS (38 assertions)` |
| `make` / `make dm` / `make -s dm-x86` | 0 / 0 / 0 | |
| `make test` | 0 | `ALL PASS`；唯一的 `service reported quiescence FAIL` 是预期反例（rebase 前一轮；之后 develop 与本分支都没有改 arm64） |
| `make test-linux` | 0 | `Linux XVM PASS`（同上，rebase 前一轮） |
| `make test-x86`（svm） | 0 | 9 个 PASS（boot、svm、lifecycle、npt、uart、mmio、irq、pt、pt-absent） |
| `make test-x86-linux` / `X86=vmx` | 0 / 0 | `x86 Linux PASS (SVM)` / `x86 Linux PASS (VMX)` |
| `make test-x86-dm` / `X86=vmx` | 0 / 0 | 两者都打印 HV-037 行与 `x86 DM PASS`；VMX 的启动日志 `x86: VT-d at 0xfed90000: on, every requester blocked` |
| `sg kvm -c 'make test-x86 X86=vmx'` ×3 连续 | 0 / 0 / 0 | 每次 9 个 PASS：boot、vmx、vmx-uart、vmx-mmio、vmx-npt、vmx-irq、vmx-lifecycle、vmx-pt、vmx-pt-absent |

`vmx-pt` 的关键行：`x86: VT-d at 0xfed90000: on, every requester blocked`；`pt-dma: 3 DMAs done; VM1 RAM written; VM0 RAM untouched;
outside blocked`；`released ok, its write blocked; assigned again ok`；`unassigned device blocked`；`IOMMU: DMA blocked: dev 0x20 (VM1)
write 0x2000000`（自检的越界写）与 `write 0x40216000`（pt1 写自己的 HPA）；`VMX HVC: done VM1 (x1=0x1000000010000ed)` 与
`(x1=0x2010000010000ed)`（pt1 两次运行的失败位全 0：BAR 不陷入、DMA 只进 VM1、越界被挡、INTx 两次到达）；`VMX EPT: VM1
gpa=0xfe700000`（最高 BAR 之外停 vCPU）；`done VM0 (x1=0xffffffff)`（pt0 的运行期分配检查全过）。QEMU 只有一个 fault 记录寄存器，
自检里连续的几次越界会让 `fault records overflowed` 出现一次，这是预期的。

变异（各做一次，确认结果后还原，`git diff` 干净）：

| 变异 | 结果 |
|---|---|
| detach 与 unmap_all 都不失效 | `vmx-pt` FAIL：`released ok, its write WRITTEN`（QEMU 的 IOTLB 里还有翻译） |
| fault 记录不清 F | `vmx-pt` FAIL：只报第一次 fault（重复 1024 次），pt1 那一行缺失 |
| attach 不写上下文表项低 64 位（P） | `vmx-pt` FAIL：`VM1 RAM NOT written`，pt1 两次运行失败 |
| DMAR 接受第二个 DRHD / 两跳路径 / 强制 INCLUDE_PCI_ALL | `vtd_test` FAIL |
| type 1 scope 也按桥的总线范围算 / 总线号为 0 的桥也算覆盖 | `vtd_test` FAIL（第一版测试存活，补了端点读出非零总线号与未配置桥两个用例后 FAIL） |
| fault 的 T 位读反 / 上下文表项不带 P / 叶子恒带 W | `vtd_test` FAIL |

## 已知缺口

- ~~**MSI 不受限（D7）**：没有中断重映射，guest 拥有的设备可以发任意中断。~~ 已由 HV-028/Intel-IR 关闭。
- 只支持一个 DRHD、一跳 scope 路径（2026-12-16 起支持多跳，见 [VT-d 根端口 spec](2026-12-16-vtd-bridge-pt.md)）、4 级表、2 MB 叶子、QI；不满足的单元整体不启用（fail-closed）。典型客户端平台有核显单元
  + INCLUDE_PCI_ALL 单元两个 DRHD，在这里不能直通。
- 没有 SNP（ECAP.SC）：设备的 no-snoop DMA 对 guest 不一致，不影响隔离。
- RMRR 不处理。fault 记录只轮询，溢出只报一次。
- 只在 QEMU（嵌套 KVM）上验证；QEMU 的 VT-d 报 ECAP.C = 0，clflush 路径被执行但 QEMU 不模拟缓存，漏掉 clflush 看不出来，真机待验。
