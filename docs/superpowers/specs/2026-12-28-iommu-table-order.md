# IOMMU 表的写入次序：新表页先进内存，再挂表项

- 状态：完成
- 基线：develop 5b4fd1c8，“发现”和“设计”里的行号按基线
- 过程：[调试记录](../../debug/2026-12-28-iommu-table-write-order.md)
- 范围：`npt.c/.h`、`vtd.c`、`vtd_tbl.c/.h`、`amd_iommu.c`、一个 host 测试（两个程序）。**不改 arm64**
- 原型与日志：`hv-artifacts/rk3588-gates/iommuorder/arch/proto/`（用完即弃，不提交）

## 结论

| 后端 | 结论 |
|---|---|
| **VT-d** | **有隔离缺陷，已修。** 设备接着时新增表页或拆块，父表项可能先于新表页进内存。不 snoop 的单元会按旧内容走表：别的 VM 的旧叶子，甚至把 IOMMU 自己的表页当成可写叶子 |
| **AMD-Vi** | 页表、中断表、命令环没有问题。**设备表有缺陷，已修**：驱动把 `Control.Coherent`（复位值 1）写成 0，IOMMU 读 DTE 不再 snoop，而驱动从不 `clflush` |
| **SMMUv3** | **本片不改**（STE 的次序后来另片修，见下）。表在 Non-cacheable 内存里，没有缓存这一层；表项用 store-release 写，已有测试 |

两处都没有在真机上观察到。证据等级：**规范**＝读过原文；**模型**＝真实驱动代码在 host 缓存模型上复现；**代码**＝读代码；**推断**。

## 发现

### 三家逐项

| 问题 | VT-d | AMD-Vi | SMMUv3 |
|---|---|---|---|
| 走表是否 snoop | `ECAP.C` = 0 时，根表、上下文表、IRT、二级页表都不保证 snoop；失效队列和等待状态总是 snoop（规范 rev 4.0 §3.10、§11.4.3） | 页表：`DTE.SD` = 0（驱动写 0）时 snoop；IRT 走表总是一致；命令环读、事件日志写带 Coherent 位；**DTE 由 `Control.Coherent`（位 10，复位 1）决定**（规范 48882 rev 3.06，表 7、§2.2.5、MMIO 0018h） | RK3588 `IDR0.COHACC` = 0（板上日志，2026-12-13）；QEMU 上驱动走同样的配置 |
| 驱动怎么做 | 不看 `ECAP.C`，一律 `clflush`（`vtd.c:119`） | 不刷缓存，且 `amd_iommu.c:194`、`:202` 把 Coherent 清掉 | 整块 2 MB 在 EL2 映射为 Normal NC、Outer Shareable（`el2_mmu.c:193`），STE 的 S2IR0/S2OR0 与 CR1 也是 NC |
| 新表页先于父表项 | **否**：`npt.c:80-86`（`child`）、`npt.c:208-217`（`split_at`）先改缓存，`vtd.c:427`、`:445` 才按地址升序刷整个池（模型） | 是：`amdvi_tbl.c:33-37`，清零在另一个编译单元里、没有 LTO，x86 按序写（模型） | 是：`s2_set`（`s2_table.c:79`）；L2 流表 `publish()` 后才写 L1（`smmuv3.c:320-321`）（代码，`stage2_race_test`） |
| 超过 64 位的表项 | 上下文项：先写 hi，后写 lo（P），同一缓存行，设备原来是 P = 0（`vtd.c:477-480`）。IRTE 同理；改绑只写低 64 位；规范要求硬件一次读完整个 IRTE。没有问题 | DTE：规范说按两次 128 位或一次 256 位读。每半都是有效位所在的字最后写；detach 先写字 0。没有问题 | STE：abort 时写字 1–7，`dsb`，最后写字 0。见下 |
| 表页何时能再用 | `inval_all` 等到完成；`unmap_all` 在 detach 之后。没有问题 | 同左，`COMPLETION_WAIT`。没有问题。2026-12-28 补：unmap 也归还空表了，页在同一把 `iommu_lock` 内、失效完成之后才会再分配（[参考映射测试](2026-12-28-stage2-model.md)的 D1） | 同左，`CMD_SYNC`。没有问题 |
| 中途失败 | `npt_map` 撤回本次叶子和空表页，仍刷池并全局失效；`iommu.c` 再 `block_all`。次序缺陷相同 | 留下部分叶子，`block_all` 先 detach 再清空。没有问题 | `s2_map` 撤回并要求失效。没有问题 |

**STE 的半新半旧（本片不改；2026-12-28 补：已修，见 [SMMUv3 的写入次序](2026-12-28-smmuv3-config-order.md)）**：Linux 在写字 0 之前多做一次 `CFGI_STE` + `SYNC`，因为硬件只保证 64 位原子。本驱动没有这一步，理论上一次跨越两次写的取 STE 可能读到旧的字 1–7。
要触发，设备必须在 attach 期间发 DMA；而交出设备前 `pci_vdev_quiesce` 已关掉 bus master 并复位功能，RK3588 的链路由 hypervisor 自己拉起（代码）。
**重做条件**：出现 attach 时仍可能发 DMA 的设备（不经 quiesce 的交接、平台设备）。
**2026-12-28 更正**：上面漏了首次交出。那时没有 quiesce，bus master 是固件留下的样子；QEMU 和 RK3588 上是关的。后来改为扫描时一律关掉，见[直通交接的三个小缺口](2026-12-28-passthrough-release-gaps.md)。

### 哪些路径会在设备活着时跑

| 路径 | 设备可能在 DMA | 谁能触发 |
|---|---|---|
| `iommu_vm_map`（`hypercall.c:529`）→ `iommu_arch_map` | **能**：VM 暂停不停设备 | 只有 Service VM：对已暂停、带直通设备的 DM VM 发 `HC_VM_MEM_REGION` MAP |
| `iommu_vm_unmap`（`hypercall.c:484`）→ 拆块 | **能** | 同上，部分 UNMAP |
| `iommu_assign` 首次填域、attach | 不能：先填表后 attach，填表后已刷池 | 创建 VM、`ASSIGN_DEVICE` |
| detach、`unmap_all` | detach 完成后不能 | 释放、销毁 |
| 静态 VM 的域 | 不改 | - |
| AMD-Vi 的 DTE | **每次 attach / detach 都受影响**；启动时每一项都受影响 | 同上 |

仓库里的程序在 VM 运行后不改 RAM 映射（见 livesplit 片的调用方表，本片没有重跑），所以 VT-d 这条今天只有 Service VM 直接发 hypercall 才走到。

### 能碰到什么

- **VT-d，旧叶子**：`npt_teardown`（`npt.c:314`）还页时不清叶子，`pg_pool_alloc` 的清零只在缓存里。guest 让设备反复 DMA 自己 RAM 窗口里还没映射的地址，窗口内就能读写**前一个域的页**，现在可能属于 Service VM 或别的 VM（模型）。
- **VT-d，层级混淆**：旧的上层表页被当作叶子表时，它的表项（`0x…7`）成了可写的 4 KB 叶子，指向 **hypervisor 的 IOMMU 表页**。写中就能改表，进而到达任意内存。模型在基线上复现了这样的叶子（`level.log`）；后半句是推断。
- **AMD-Vi**：若硬件真的不 snoop，释放后的设备可能继续用内存里的旧 DTE，走已经还给池的表；启动时内存里的 `V` = 0 等于不翻译（模型；真机影响是推断）。
- VT-d 的窗口到 `inval_all()` 完成为止。脏缓存行随时可能被换出，所以**只调整刷的次序不够**：子表必须先刷完，父表项才能写下去。反过来，即使没有换出，基线的升序刷池也会出错（`vtd-base-noevict.log`）。

```mermaid
sequenceDiagram
    participant S as Service VM
    participant V as vtd.c / npt.c（缓存）
    participant M as 内存
    participant U as VT-d 单元（ECAP.C = 0）
    participant D as VM3 的设备（guest 控制）
    Note over M: 页 P 曾是 VM2 的叶子表，内存里仍是 VM2 的叶子
    D-->>U: 反复 DMA 到尚未映射的 GPA
    S->>V: PAUSE VM3，MEM_REGION MAP
    V->>V: 取页 P，在缓存里清零
    V->>V: 父表项 → P（也在缓存里）
    V->>M: 父表项先到：被换出，或刷池先刷到它
    U->>M: 读父表项，再读 P：VM2 的旧叶子
    U->>D: DMA 落到 VM2 原来的页
    V->>M: P 的内容才写回
    V->>U: inval_all，窗口关闭
```

## 设计

**D1（VT-d）**：`struct npt_fmt` 加一个成员 `void (*publish)(const u64 *t)`：新表页填好之后、挂上之前调用；NULL 表示走表的一方与缓存一致。
- `npt.c` 只有 `child()` 和 `split_at()` 两处挂表，各在写 `*e` 之前调用；`child()` 多收一个 `f`。
- `vtd_fmt.publish = vtd_publish`，`vtd.c` 里的实现就是 `flush(t, 4096U)`。`npt_fmt_svm`、`ept_fmt` 不设，行为不变。
- 收尾的整池 `flush` 和 `inval_all` 保留：叶子和父表项由它们写回。父表项此后何时到内存都安全，因为子表已经在内存里。
- `vtd_test.c` 只链接 `vtd_tbl.c`，在同一个修复提交里补一个 `vtd_publish` 桩。

沿用的模式：`npt_fmt` 本来就是 Strategy，这里只加一个策略点，不新增抽象。

**D2（AMD-Vi）**：加 `CTL_COHERENT (1ULL << 10)`，在 `:194` 和 `:202` 两次写 CONTROL 时都带上。Linux（`init.c:2666`）和 Xen（`iommu_init.c:65`）都强制置位，规范的 IVHD 推荐值也是 1。

参考：Linux `pfn_to_dma_pte` 先刷新表页，再写并刷父表项；Xen `vtd/iommu.c:402-412` 拆块时先填满、刷表页，再写并刷父表项；ACRN 每写一项就刷（`pagetable.c:135-140`：先逐项填子表，再挂）。bao、xvisor 没有查到可比的 VT-d 实现。

### 放弃的方案

| 方案 | 理由 |
|---|---|
| 只改刷池次序（先子后父，或倒序） | 换出不受刷的次序约束 |
| 还页时清零并刷 | 堵住旧叶子，但拆块时设备会短暂看到空表，对仍属于它的页报 fault |
| 在 `pg_pool_alloc` 里刷 | 拆块的 512 项是分配之后才填的；而且改动波及 arm64 和 CPU 的表 |
| 每次写表项都刷（Linux 做法），去掉整池刷 | 更省 `clflush`，但要改 `npt.c` 的每个写点。属于性能，另议 |
| `ECAP.C` = 0 就拒绝该单元 | 客户端平台失去直通 |
| 改表前先 detach 设备 | 丢掉正常 DMA |
| AMD-Vi 对 DTE 做 `clflush` | 一个控制位就够 |
| 顺手给 STE 加一次 `CFGI_STE` + `SYNC` | 现在走不到，却要多一轮 RK3588 门禁（后来与 `GBPA` 合成一片做了） |

### 不做

性能（整池刷）、`CAP.RWBF`（这种单元已被拒绝）、拆块的 BBM（livesplit 已裁定）、PROTECT 跟随域、`iommu.c`、`pt_mmio.c`、vGIC、`vmexit.c`。

## 测试

QEMU 的 IOMMU 直接读 guest 内存，**任何 QEMU 门禁都看不到这两个缺陷**，只作回归。新增 `tests/host/iommu_order_test.c`，编成 `iommu_order_vtd_test`、`iommu_order_amd_test` 两个程序，跑真实的驱动、表代码和页池：

- **拦截写**：产品源文件用 `-fsanitize=thread` 编译，不链接 libtsan，`__tsan_*` 回调由测试实现。`clflush` 由 `iommu_order_asm.h` 的汇编宏换成对模型的调用。因此这两个程序不带 ASan。
- **缓存模型**：每个 8 字节字记录内存里可能有的全部值，即上次刷回的值和之后写过的每个值；`clflush` 收敛到当前值。这覆盖所有换出时机，不靠随机。初始内存是垃圾，不是 0。
- **单元**：每次写、每次刷之后，按所有可能的值走全表，也走上次失效之后缓存过的表页。DTE 在 Coherent = 1 时只读当前值，AMD-Vi 的页表总是只读当前值。
- **用例**：先跑定向用例（复用旧表页、拆块、页池耗尽），再跑随机步骤。`argv[1]` 是种子，`argv[2]` 是步数（默认 1、60）。页池 16 页。

检查项：

| 检查 | 内容 | 对应 |
|---|---|---|
| O1 | 设备只走得到本 VM 当前映射的页，且只经过驱动的表页 | A1、A5、A6 |
| O2 | 调用前已映射、没被撤的页始终可达；调用新映射的页返回时可达 | A2、A3 |
| O3 | unmap / detach 返回时，被撤的内容没有留在单元的缓存里 | A4、A5 |
| O4 | 被挡住的设备从不翻译；上下文项 / DTE 没有半新半旧 | A7、A8 |
| O5 | 没有写漏出模型 | A9 |

## 验收

| # | 条件 | 怎样会假通过 |
|---|---|---|
| A1 | 设备接着时 MAP 新增 1、2、3 级表页，任何时刻都走不到该 VM 当前映射以外的页，也走不出表页池 | 新表页没被用过、内存里是 0。先让另一个 VM 用散页填满再释放，并断言复用到了它的页 |
| A2 | 设备接着时拆块，未撤部分每一段的首页、尾页始终可达 | 只查“走不到别人的页”：旧内容为 0 时，去掉拆块的 publish 照样通过 |
| A3 | MAP 返回后，新映射的首页、尾页按每一个可能的值都可达；单元也没缓存“不存在” | 只有“不该到”的检查时，什么都不写回也会通过 |
| A4 | UNMAP 返回后，撤掉的页走不到，上次失效之后也没再见过 | 只数失效次数：先失效后刷也算一次 |
| A5 | detach 返回后设备被挡住，单元没缓存旧表项和旧表页 | 只看当前值，不看缓存 |
| A6 | 表页耗尽时 A1–A5 仍成立 | 池太大，从不失败：断言被拒绝次数 > 0 |
| A7 | AMD-Vi：启动后和每次 attach / detach，单元可能读到的 DTE 都有效 | 初始内存为 0；或只比较寄存器常量 |
| A8 | 上下文项 / DTE 没有半新半旧的状态 | 只在 hook 返回后检查 |
| A9 | 测试本身：没有漏掉的写，没有失效的 `clflush` 替换 | 编译器把清零换成 `memset`，或汇编宏没生效 |
| A10 | 原有测试不改断言即通过；SVM / EPT 路径没有新的 `clflush` | - |

**实现与关卡①文本的差别**（A3、A7、A9 三行已按实现改写）：

- **A3**：原文要求每一级只剩一个可能的值。实现不管有几个值，只要求每个值都走到正确的页，这才是设备看得到的性质；另外多查了缓存的“不存在”。只查每段的首页和尾页。
- **A7**：原文要求断言 Coherent 置位。实现不比较这个位，模型按它决定读 DTE 是否 snoop，没有它就会读到旧 DTE 而失败。只看 3 个设备，不是全部 65536 项。
- **A9**：原文要求 `clflush` 计数 > 0。实现没有计数：汇编宏不生效时，启动阶段就因根表项没进内存而失败。漏写在每个 hook 返回后都查，不只在结束时。

## 结果

提交：3a5cc69c（D1）、1ad3e9c3（D2）、713e0267（测试）。

| 项 | 结果 |
|---|---|
| 基线 | 两个程序都失败，各 10 次结果相同。VT-d：VM3 的设备经 VM2 用过的表页走到不属于它的页。AMD-Vi：启动后设备 0x20 的 DTE 在内存里可能还是 0 |
| 修复后 | 两个程序都通过，各 50 次，步数每次相同（VT-d 54102，AMD-Vi 336798） |
| 随机种子 | 种子 1–100，两个程序都是 0 失败 |
| 编译器 | gcc 9–14 × `-O0`、`-O1`、`-O2`、`-O3`、`-Os` 共 30 种：基线全部失败，修复后全部通过 |
| 变异 | 52 个：杀掉 47 个，另外 5 个杀不掉（见下），与预期一致 |
| 漏插桩 | 逐个去掉文件的回调，或去掉 `clflush` 宏：都失败；`.bss` 不改名则链接不过 |
| `make host-test` | 通过 |
| `publish` 调用点 | `npt.o` 里两处：`split_at`，以及内联进 `npt_map` 的 `child`。`npt_fmt_svm`、`ept_fmt` 不设它 |
| x86 QEMU（修复阶段，D） | `make X86=svm test-x86`、`make X86=vmx test-x86` 通过，含直通用例；只作回归 |

种子、编译器两行用的是 RED 阶段的临时修复，它与提交的产品代码只差注释。

**开销**：每新增一个表页多刷一次 4 KB，约 11000 个 TSC 周期；每次 map 本来就要刷整个 96 页的池，约 375500 个。新增一个表页的 map 因此多约 3 %。这是在一台 x86 主机上用独立小程序测的中位数，不含失效命令。

### 变异

原定的 20 个和测试专家另加的 27 个都被杀。**杀不掉的 5 个**：

| 变异 | 理由 |
|---|---|
| VT-d：去掉 `mfence` | 模型把 `clflush` 当作立即完成 |
| VT-d：`unmap_all` 不失效 | 之前的 detach 已失效 |
| AMD-Vi：`unmap_all` 不失效 | 同上 |
| AMD-Vi：第一次写 CONTROL 不带 Coherent | IOMMU 还没启用，不读 DTE |
| AMD-Vi：拆表时留下旧叶子 | 设备已 detach，页再分配时会清零，而页表走表 snoop |

## 门禁

- **跑的是哪个提交**：D 上的门禁跑在 f946a149。它比合入的 713e0267 多一个提交，只改 `tests/integration/run_linux_xvm_test.py` 里命令回复标记的打法，该提交没有合入。两者的产品代码、Makefile、host 测试相同；713e0267 另在干净导出里构建并跑过 `make host-test`。
- **最终门禁（D，2026-12-27，f946a149）**：全部通过。`make test`；`make test-linux` 两次；`make X86=svm test-x86`、`make X86=vmx test-x86`；`make X86=svm test-x86-linux` 三次、`X86=vmx` 一次；`make X86=svm test-x86-dm`、`make X86=vmx test-x86-dm`；`make host-test`；`make test-hsm-fuzz`；300 s 的 `make test-soak`。
- **每个提交**：3a5cc69c、1ad3e9c3、713e0267 都单独构建并通过 `make host-test`，没有警告。
- **门禁时重做的变异**：去掉 `child` 的 publish、去掉 `split_at` 的 publish、去掉 Coherent，对应的程序都失败；恢复后都通过，种子 1–100 为 0 失败。
- **RK3588（2026-12-27）**：两个 Linux VM 的启动与检查跑了一次，通过。镜像在 f946a149 上构建，`hypervisor.bin` 与 713e0267 以及基线 5c5f6155 的逐字节相同，所以只是回归，对这两个修复不说明什么。

## 没有验证的部分

- 模型不含：`mfence`、中断表、未插桩的产品目标文件里编译器排出的写次序。
- 已知缺口：VT-d 的 IRTE 改写漏了 `clflush`，或次序不对，现在没有测试能发现（评审去掉 `x86_iommu_rte` 里的 flush，测试仍通过）。现有代码是对的；下次改中断重映射时把 IRTE 加进这个模型。
- 真机：没有 VT-d 或 AMD-Vi 的机器跑过；`ECAP.C` = 0 的单元有多常见没有查。现代 AMD 处理器内部是否真的理会 Coherent 位不知道。
- VT-d 规范读的是 rev 4.0，代码注释引用的是 4.1。SMMU 规范和 MMU-600 TRM 没有读到，SMMU 一栏按 Linux 源码、已有板上日志和代码。2026-12-28 补：STE 部分已按 IHI 0070 H.a 原文核对，见上。
- `stlr` 对 SMMU 走表是否足够仍是推断；Linux 注释说 `cmpxchg64_release` 就够，与之相符。
