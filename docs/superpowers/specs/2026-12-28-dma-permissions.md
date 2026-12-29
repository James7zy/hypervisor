# VM 只读的页和它的直通设备

- 状态：RED、GREEN 完成；独立审查 PASS；共用门禁、RK3588 通过；关卡② 通过（Quality 环架构师，2026-12-28）
- 基线：develop 1dc6b81d，行号按基线
- 来源：[参考映射测试](2026-12-28-stage2-model.md)的已知缺口 1、2
- 证据：`hv-artifacts/rk3588-gates/dmaperm/arch/`：原型 `fix.diff`（由 `apply.py` 生成）、模型改动 `model.py`、长跑 `fixm.long`、`make host-test` `fixm.hosttest`、变异 `mut.log`、`mut2.log`。都是一次性的，不提交。RED、GREEN 的记录在 `dmaperm/red/`、`dmaperm/green/`

证据等级：**实测**＝产品代码在 host 模型上跑出来；**源码**＝读代码；**推断**＝没有观察到。没有在 QEMU 或开发板上观察过。

## 结论

1. **今天没有程序走得到有害状态**（源码）。HSM 只发 R/W/X + WB，`SET_MEMSEG` 的 `attr` 必须为 0，Service VM 的 root 用 ioctl 也造不出只读页。要内核直接发 hypercall。
2. **但 hypercall 作了一个没有兑现的保证**：DM 拉起的 VM 的 RAM 是 Service VM 借出的页。只读地借一页，得到 `HC_OK`，那个 VM 的直通设备却能写它（实测）。这一页可能是 Service VM 自己在用的，或同时借给了另一个 VM。所以不只是“VM 写自己的只读页”，代码里 `still the target's own` 的注释不对。
3. **修法是拒绝**：RAM 窗口里的只读页与直通设备互斥，后来的一方得到 `HC_EBUSY`。只改通用层，三种架构同时生效，不碰任何 IOMMU 的表。
4. **内存类型不是缺陷**，写成规则。**切开 AMD-Vi 的 2 MB 叶子不改**，把后果写进 hypercall 的说明。

## 谁能做什么

| 途径 | 能造出只读或 Device / NC 页吗 | 页是谁的 | 设备够得到吗 |
|---|---|---|---|
| `HC_VM_MEM_REGION` MAP，目标是 DM 拉起的 VM 的 RAM 窗口 | **能**，只有 Service VM 的内核 | Service VM 的 RAM（`hypercall.c:501` 限定） | **能，读写**：`iommu.c:60` 不带权限 |
| 同上，PROTECT | **能** | 同上 | **能，读写**：域不跟 |
| 先造只读页，再 `HC_DEV_ASSIGN` | **能** | 同上 | **能**：`mirror`（`iommu.c:53`）按地址填域 |
| MAP / PROTECT 到声明的 MMIO 窗口（ivshmem） | 能 | Service VM 的 RAM | 不能：域只含 RAM 窗口 |
| 对静态 VM 的 RAM PROTECT | 能 | 它自己的分区，不会给别的 VM | 能写，只是它自己的页 |
| 给静态 VM 在 RAM 之外 MAP 一页 | 能 | Service VM 的 RAM | 不能：静态域只有配置的 RAM |
| HSM `SET_MEMSEG`、`MEM_REGION`、`UNSET_MEMSEG` | 不能（`hsm_main.c:933`、`:1029`、`:1038`） | — | — |
| DM、guest、VM 之间授权 | 不能；没有 VM 间授权，写保护只有上面的 PROTECT | — | — |
| 静态 VM 的初始映射、Service VM 看 VM1 的窗口 | 一律读写 | — | — |

别的 VM 的内存，只有它被 Service VM 只读地共享进来时才碰得到。没有映射进来的页，设备到不了（参考映射测试的 I7，实测）。

## 发现与裁定

| # | 发现 | 位置 | 等级 | 裁定 |
|---|---|---|---|---|
| F1 | 只读页对直通设备可写，`HC_OK` 不实 | `hypercall.c:477-485`、`:529`，`iommu.c:60`，`smmuv3.c:287`，`vtd.c:431`，`amdvi_tbl.c:45` | SMMU 实测：25 个种子 × 1000 步，DMA 碰到只读页 595 次，表项是读写。VT-d、AMD-Vi 源码 | **修：拒绝**。潜伏，没有程序走到 |
| F2 | Device / NC 页在域里是 WB 或不带类型 | 同上 | 域的内容实测；后果推断 | **不是缺陷，写成规则**，理由见下 |
| F3 | 部分 UNMAP 切到 AMD-Vi 的 2 MB 叶子，设备全部被挡住，返回 `HC_OK` | `amdvi_tbl.c:97`，`iommu.c:70` | 源码；同一条降级路径已有 host 用例 | **不改代码，补说明**，理由见下 |

**F2**
- 这一页一定是 RAM，来源限定在 Service VM 的 RAM 内，不会是设备寄存器。
- 类型是 CPU 映射的属性。guest 不靠 Stage-2，自己在 stage 1 就能把任何 RAM 映射成 Non-cacheable（没有 FWB 时），同一页的设备访问照样是 WB。域跟着变，也消除不了这种不一致。
- 受影响的只有能访问这一页的双方看到的数据新旧，不扩大谁能到达什么（推断）。
- KVM + VFIO 也不跟：`vfio_iommu_type1.c:1429`、`:1744` 一律 `IOMMU_CACHE`。

**F3**
- `HC_OK` 说的是“这些页撤回了”，这是真的：返回时 CPU 和设备都到不了。设备被挡住是安全的一边，也打印。
- 三种架构在 IOMMU 页池用完时都会这样，调用方本来就要能接受。只教 AMD-Vi 拆块，消不掉这种结果。
- 发起者只能是 Service VM，它本来就能销毁这个 VM。仓库里没有程序部分撤 RAM。
- 改成先拒绝，会让一次合法的收回失败，[拆块 spec](2026-12-28-stage2-live-split.md) 已裁定那要由用户决定。

## 别人怎么做

| 实现 | 只读页对设备 |
|---|---|
| ACRN | 只读：VT-d 直接用 EPT（`dm/vpci/vpci.c:230`），`write_protect_page` 因此也管设备 |
| bao | SMMUv2 直接用 VM 的 Stage-2（`armv8-a/iommu.c:30-31`），自然一致 |
| KVM + VFIO | QEMU 把只读段以只读映射给 VFIO（`hw/vfio/container-legacy.c:212`）。KVM 自己的写保护（脏页跟踪）不管 VFIO 的域（推断：两套表互不相干） |
| Xen | `p2m_ram_ro` 只给 `IOMMUF_readable`（`arch/x86/include/asm/p2m.h:1020`） |
| Xvisor | 直通的区域一律读写映射（`emulators/pt/platform.c:163`） |

主流的语义是“只读就对设备也只读”。我们各自建表（ADR-0043），要跟就得改三个后端。

## 设计

不变量：**VM（DM 拉起的或静态的）的 RAM 窗口里有只读页时，它没有能 DMA 的直通设备；反过来也一样。** 两边的改动都在目标的 `vm_lc_lock` 下，所以没有竞争。

```mermaid
sequenceDiagram
    participant S as Service VM
    participant H as hypercall.c
    participant I as iommu.c
    Note over H,I: 全程持目标的 vm_lc_lock
    S->>H: MAP / PROTECT，没有 W，碰到 RAM 窗口
    H->>I: iommu_vm_owns(m)
    alt 有设备（含被 block_all 挡住的）
        H-->>S: HC_EBUSY，什么都没变
    else 没有
        H->>H: 改 Stage-2
        H->>I: 成功后 iommu_vm_ram_ro(m)
        H-->>S: HC_OK
    end
    S->>H: DEV_ASSIGN
    H->>I: iommu_assign
    I-->>H: 有记录：-1，设备仍被挡住
    H-->>S: HC_EBUSY
```

1. `iommu.c`
   - 每个 VM 一个 `ram_ro` 标志，在 `iommu_lock` 下。
   - `iommu_vm_owns(m)`：表里有没有 `m` 的设备，**按归属，不看是否接着**。
   - `iommu_vm_ram_ro(m)`：置标志。`iommu_assign_group` 见到标志就走原有的失败出口。
   - `iommu_vm_release` 清标志：destroy 走它；create 失败的回滚也走它，那时还没有只读页。
   - `shortcut:` 注释：标志保留到销毁，那一页后来撤了或改回读写也不清。升级条件：有 DM 先造只读页、去掉、再分配设备。
2. `hypercall.c` `mem_region_locked`
   - 在窗口检查和 `pci_vdev_bar_hit` 之后、动表之前判断：不是 UNMAP、没有 W、与 `[mem_base, mem_size)` 有重叠，且 `iommu_vm_owns`，返回 `HC_EBUSY`。
   - PROTECT 和 MAP **成功后**才置标志；失败的调用不留痕迹。
   - MAP 中途失败会撤回已映射的部分，不记录。撤回本身再失败，就会留下没有记录的只读页（已知缺口 3）。
   - 删掉旧的 `shortcut:`。
   - 同时不合法（未对齐、源越界）又要被拒的调用，得到 EBUSY 还是 EINVAL 都可以。
3. `iommu.h` 声明并说明这条规则；`hypercall.h` 的 MEM_REGION 说明加两句：EBUSY 的新原因；域跟不上时 VM 的设备会被挡住，调用仍是 `HC_OK`。DEV_ASSIGN 的 EBUSY 也加上这个原因。

没有新 arch 钩子，没有新设计模式。

**对 ABI**：没有新调用、参数、返回位、错误码，不加 minor。原来“成功”的一种调用现在被拒。先例是 OP-TEE 客户端的 RAM（EBUSY）和直通 BAR（EINVAL），两次都没加 minor。

**SMMU 一侧为什么不需要讨论次序**：设备接着时权限不会收紧，所以没有要失效的旧的可写 TLB 项，没有路上的写，没有拆块，也没有新的 `F_PERMISSION` 事件和限流问题。标志置上之前，最后一个设备的 detach 已经 `CMD_SYNC` 完成（`iommu_release`）。

## 放弃的方案

| 方案 | 理由 |
|---|---|
| **域跟随权限**（主流语义） | `vm_arch_gpa2hpa` 要带出权限，三个后端的 map 要带权限；PROTECT 还要给 AMD-Vi 写 protect 和拆块，在 SMMU 上会拆正在用的 2 MB 块，正是拆块 spec 的重做条件 2（BBML 0 的 SMMU 上设备 DMA 可能中止）。没有人用。**有真实需求时改做这个**，那时去掉拒绝，只会放宽 |
| 只让 MAP 的权限进域，PROTECT 仍拒绝 | 不碰拆块，但仍要改钩子和三个后端，换来的功能没有人用 |
| 只读页不进域（设备读写都失败） | 改动小，但 `HC_OK` 之后设备读不到这一页，是另一种不实；而且 UNMAP 要求整段已映射，会误入 `block_all` |
| `block_all` 后返回 `HC_OK` | 因一页只读停掉全部设备，调用方不知道 |
| 只写文档 | 隔离边界上的保证由 hypervisor 作出，应由它兑现；拒绝也只要几十行 |
| 分配设备时逐页查 Stage-2 的权限，不用标志 | 更精确，但要加 arch 钩子。没有人先造只读页再分配设备 |
| AMD-Vi 拆 2 MB 叶子 | 见 F3；运行中换大小在 AMD 硬件上是否安全没有依据，也没有 AMD 板子可测 |

## 范围

- 做：上面三处，受影响的测试桩和用例，文档。
- 不做：任何 IOMMU 后端；HSM、DM；类型；AMD-Vi 拆块；静态 VM 的域不跟 UNMAP / MAP（设备只碰它自己的分区，源码）。
- 不碰 lostwake 的文件：vGIC、`vmexit.c`、`vpsci.c`、`irq_handler.c`、`lifecycle_model_test.c`。最后一个只桩了 `iommu_vm_release`，不用改。
- 新发现记成已知缺口，不追加。

## 验收标准

| # | 标准 | 怎样会假通过，怎样排除 |
|---|---|---|
| A1 | `stage2_model_test`：目标持有设备（含被挡住的）时，RAM 窗口里没有 W 的 MAP、PROTECT 返回 EBUSY，表、域、TLB 都不变 | 从没走到：计数 `ro-map-with-device`、`ro-protect-with-device`、`ro-with-blocked-device` 都必须非 0 |
| A2 | 同上：造过只读页的 VM 在 CREATED 时 `DEV_ASSIGN` 返回 EBUSY，页池够用也一样；destroy 再 create 后又能分配 | 因页不够而拒绝也是 EBUSY：先判断标志，单独计数 `assign-with-ro`，非 0；销毁后又分配成功的 `assign-after-ro-vm` 也非 0 |
| A3 | 同上：DMA 能到的页，参考映射里一定有 W。原来的计数 `gap:dma-can-write-ro` 换成这条断言，`dom_want()` 的注释去掉第一条缺口，保留类型那条 | 设备太少：DMA 成功次数非 0 |
| A4 | `hypercall_test`，桩可以设定“有设备”：MAP 和 PROTECT 只读得 EBUSY 且 arch 没被调用；同一调用带 W、UNMAP、只读但在 MMIO 窗口、静态 VM 的 RAM 之外，都照常；只盖住窗口边上一页也拒绝；静态 VM 的 RAM 上 PROTECT 只读也拒绝；成功才记录，arch 失败不记录 | 桩总返回 false：每个拒绝用例配一个只差“有无设备”的通过用例 |
| A5 | `iommu_test`：置标志后 `iommu_assign` 返回 -1 且后端一次没被调用；别的 VM 不受影响；`iommu_vm_release` 之后恢复；`iommu_release` 单个设备不清标志；被 `block_all` 的设备仍算 `iommu_vm_owns` | 因别的原因 -1：清标志后同一调用必须成功 |
| A6 | 类型不受影响：带 W 的 Device、WC 页，有设备时仍是 `HC_OK` | 模型里这类 DMA 计数 `gap:dma-wb-to-nc` 非 0 |
| A7 | 在 1dc6b81d 的产品代码上，A1、A2、A4 失败，且是断言失败 | 编译失败也算失败：基线上补两个空的 `iommu_vm_*` 再跑，要看到断言的报错行 |
| A8 | `make host-test` 通过；其他现有断言不改期望值；`stage2_race_test` 的 `protect_ro` 仍通过 | — |
| A9 | 长跑：系统层 500 个种子 × 4000 步 | 同 A1–A3 的计数 |
| A10 | qemu_virt、rk3588、svm、vmx 四种构建 0 警告；架构边界检查通过 | — |

**变异**：28 个，全部要抓到。抓到它的测试：模＝`stage2_model_test`，逐＝`hypercall_test` 或 `iommu_test`。

| 类别 | 变异 |
|---|---|
| 漏拒绝，模 + 逐 | 不查 MAP；不查 PROTECT；持有设备时不拒绝；只数接着的设备；只数表里第一项；带 X 的只读页不算；分配时不看标志；PROTECT 做完才拒绝 |
| 漏拒绝，**只有逐** | 要求整段在窗口内；只看起始地址；只对 DM 拉起的 VM 生效；分配时不看静态 VM 的标志；域建好之后才拒绝 |
| 漏记录、早清除，模 + 逐 | PROTECT 不记；MAP 不记；记到别的 VM；UNMAP 时清掉；一个 VM 销毁清掉所有 VM 的 |
| 早清除，**只有逐** | 收回一个设备就清掉 |
| 多拒绝，模 + 逐 | 销毁不清标志；只在有设备时才清；PROTECT 失败也记；MAP 没做完就记；MMIO 窗口也算；任何 VM 的设备都算；UNMAP 也拒绝；带类型的也拒绝 |
| 返回值，模 + 逐 | EINVAL 代替 EBUSY |

## RED 与 GREEN

两个提交，修复在前，各自能构建并通过 `make host-test`：

- **修复**：产品代码，加受它影响的测试。
  - 五个链接 `hypercall.c` 的测试（`hcall_race`、`hook_contract`、`hypercall`、`pause_confirmation`、`sched`）各补两个桩。
  - **只补桩不够**，设计时写错了：旧的 `stage2_model_test` 把“设备能写只读页”当作正确答案，还要求它发生过，修复后必然失败。所以模型的改动随修复提交，新不变量是 I9。
- **测试**：`hypercall_test`、`iommu_test` 的逐次用例，看的是模型看不到的部分。

## 门禁

- `make host-test`。
- QEMU（只在 D）：`make test`；`X86=svm`、`X86=vmx` 各一次 `test-x86`、`test-x86-linux`、`test-x86-dm`；`make test-linux`。都是回归：带 `--pt` 的 DM 仍能分配设备；svm 的 npt 场景对**没有设备**的 VM1 PROTECT 只读，仍须成功。
- RK3588：断电启动，两个 Linux VM 到 shell，VM1 的直通网卡能发包、有中断（原写“能收发”：板上没有会应答的对端，测不了接收）。只算回归，板上没有程序造只读页。
- 不加 QEMU 场景：改动是通用层的判断，QEMU 不会多证明什么。

## 结果

| 项 | 结果 |
|---|---|
| 基线（A7） | 产品代码加两个空函数：三个测试都是断言失败，各跑 10 次输出相同（`red/base-*.log`）。模型换 60 个种子，两个方向的 I9 都报过 |
| 修复后 | 三个测试各跑 50 次，全过，输出相同（`red/fix-50runs.log`） |
| 计数（A1–A3、A6，默认参数） | 有设备时拒绝只读 MAP 452 次、PROTECT 92 次，其中设备已被挡住的 21 次；有只读 RAM 时拒绝分配 60 次；销毁重建后又分配成功 46 次；DMA 成功 689 次，碰到非 WB 页 425 次 |
| 长跑（A9） | 种子 1000–1499 × 4000 步通过（`green/long.log`）。此前绑核跑的一次在种子 1309 的准备阶段失败，见已知缺口 6（已关闭） |
| 变异 | 28 个全部抓到（`green/mutants.log`）：模型 22 个，另外 6 个只有逐次用例抓到 |
| 构建（A8、A10） | 两个提交上各 6 个构建（arm64 四个：qemu_virt、rk3588，有、没有 SMMU；x86 两个：svm、vmx），0 警告；架构边界检查、`make host-test` 都是 rc = 0（`green/builds.sum`） |
| QEMU（D，各一次，`green/gates.sum`） | `make test`、`X86=svm test-x86-dm`、`make test-linux` 通过。只算回归：没有场景造只读页给有设备的 VM |
| 提交 | 修复 `7803e8fc`，测试 `d2462cff`（叠在 develop 1dc6b81d 和切片 lostwake 上）。开发分支上是 c6f2b0cd、1853c12f，补丁内容相同 |
| 独立审查 | PASS，三条 minor（`review.md`）：复位没有测试（已知缺口 8，已关闭）；arm64 的日志说错原因（已知缺口 9，已关闭）；ADR-0043 仍指向已删的 `shortcut:`（已随文档改） |
| 共用门禁（d2462cff，`stack13/gate/sum`、`sumH`、`builds.sum`） | 全部通过：`make test`；svm、vmx 各一次 `test-x86`（含对没有设备的 VM1 PROTECT 只读的 npt 场景）、`test-x86-linux`、`test-x86-dm`；`make test-linux` 三次；soak；OP-TEE 两项。`make host-test` rc = 0，0 警告；基线上三个测试仍失败；种子 8000–8499 × 4000 步通过；变异 28 个全部抓到 |
| RK3588（`stack13/board/`，Linux 镜像上电一次） | 通过：两个 Linux VM 到 shell；VM1 的直通网卡经 SMMU 发 200 个包，中断照常。**没有测接收**：对端不应答，ping 全部丢失，和以前的板上运行一样。只算回归 |
| 拒绝本身 | **只有 host 证据**：QEMU 和板上都没有场景给有设备的 VM 造只读页，也没有反过来的 |
| 关卡② | 通过。判断只在通用层，由真实的 `hypercall.c`、`iommu.c` 在 host 上跑出，28 个变异全部抓到；QEMU 和板子证明正常的直通没有受影响。已知缺口 8、9 留给下一片，不阻断（已做，见“后续”） |

## 已知缺口

1. 带直通设备的 VM 不能有只读 RAM；写保护式的脏页跟踪、只读共享页要用时，按“域跟随权限”重做。
2. 标志保留到销毁（见设计 1）。
3. **撤回失败时漏记**：没有 W 的 MAP 中途失败、撤回已映射的部分又失败时，会留下没有记录的只读页，之后分配的设备能写它。只在理论上存在：撤回的正是同一次调用、同一把锁内刚建的叶子，不用拆块，也就不用分配表页，没有失败的理由（源码）。真发生会打印 `mem_region: … rollback … failed`。
4. 域不带内存类型（F2，规则）。
5. AMD-Vi 不拆 2 MB 叶子（F3）。触发条件同拆块 spec 的条件 1。
6. ~~host 测试台的 SMMU 准备阶段怕抢不到 CPU~~：**已关闭**，见“后续”。
7. VT-d、AMD-Vi 上没有跑过这个用例；判断在通用层，与后端无关（源码）。
8. ~~没有测试看到标志经过 `HC_VM_RESET` 仍在~~：**已关闭**，见“后续”。
9. ~~因标志拒绝设备时，日志说错原因~~：**已关闭**，见“后续”。
10. **无害的产品改动仍可能让 `stage2_model_test` 因计数为 0 而失败，已从约三分之一降到约 7%**（旧问题）：产品多拿或少拿一次锁，随机序列就变。取 160 段别的种子、默认 25 × 1000 步，有某项“不能为 0”的计数为 0 的：本片之前 52 段，几乎都是分配设备时页不够；SMMU 页池从 6–10 页改成 4–10 页后 11 段（分配 5、PROTECT 4、UNMAP 3，后两项是 Stage-2 页池不够）。默认种子是确定的，现在通过。只看到 `a count that must not be 0 is` 而没有别的 FAIL，是覆盖不够，不是产品的错。改法：换一段种子。

## 后续：缺口 6、8、9

- 基线 b03e68d1；提交 `6c22318c`（日志）、`03009271`（测试）。证据：`hv-artifacts/rk3588-gates/dmarec/`。
- 产品只改了一行日志，没有改变任何行为。

| 缺口 | 做法 |
|---|---|
| 8 复位 | `stage2_model_test` 加两步。**`HC_VM_RESET`**：各种状态下都发，返回值按参考；成功后 VM 是 CREATED、不在暂停、vCPU 全 OFF、下次从头装入，Stage-2、MMIO 窗口、设备、I9 的标志都和之前一样（新不变量 I10）。**VM1 自己重启**：产品里是另一条路（`vm_guest_stop`、`vm_restart`，没有 hypercall）；之后只剩它自己的 RAM，还原途中复位得 EBUSY。重启请求挂起时 Service VM 先复位，请求作废 |
| 9 日志 | arm64 的括号里加上 `read-only RAM`；`tests/svm/expect/smmu-refused.txt` 是唯一写着这串文字的期望。x86 不改：启动时那一行只用于静态 VM，这时不会有只读 RAM（源码）；运行期分配失败本来就什么都不打印，任何原因都一样 |
| 6 测试台 | 去掉应答线程。准备阶段把 SMMU 的寄存器页设为只读：驱动每写一次就陷入，单步执行这一条，在下一条指令之前应答。产品的一百万次上限没有动。不再重试，所以 `CMDQ_PROD` 的检查也管到初始化时的命令。只能在 x86 host 上用，和 `stage2_race_asm.h` 一样 |

放弃的做法：应答线程让出 CPU 或提高优先级，仍然看调度；用定时器信号应答，TSan 会推迟异步信号；给产品的等待循环加测试钩子，要为测试改产品。

| 验证 | 结果 |
|---|---|
| 复位后清标志的变异 | 旧模型放过（`red/reset-mutants-old-model.log`），新模型抓到：`I9: device … for VM…, which has read-only RAM: answer 0` |
| 变异（`green/mutants.log`） | 本片的 28 个仍全部抓到；为复位和重启新写的 12 个也全部抓到。旧模型放过其中跑过的 10 个，这里面有 5 个另外两个测试也不抓：清标志、收回设备、丢掉 MMIO 窗口、还原途中复位回 EINVAL、重启时留下 Stage-2。全部由真正的断言抓到，没有一个只靠计数为 0 |
| 绑在一个核上准备 | 300 次全过；旧测试台同样绑核，20 次失败 20 次（`green/pinned.log`）。`stage2_race_test` 绑核 5 次全过 |
| 耗时 | 0.73 s，没有变（10 次的中位数） |
| 可重现 | 50 次输出相同 |
| 计数（默认参数） | 复位成功 110 次，其中 30 次 VM 有设备、7 次是静态 VM；重启 73 次，另有 28 次被复位作废；有标志的 VM 复位后分配被拒 67 次。这些项为 0 时测试自己失败 |
| 长跑 | 种子 9000–9499 × 4000 步通过（`green/long.log`） |
| 构建 | 两个提交各 6 个构建，0 警告；架构边界检查、`make host-test` 都是 rc = 0（`green/builds.sum`） |
| QEMU（D，一次） | `make test` 通过（`green/g-test.log`），其中 smmu-refused 场景看到新的日志文字 |
| 独立审查（43735f4a，`review.md`） | PASS，两条 minor，都改进了测试提交：页池大小（缺口 10）；静态 VM 的复位 |
| 共用门禁（b37c20e1，`stack14/gate/sum`、`sumH`、`builds.sum`） | D 上 12 项各一次通过，没有重跑：`make test`；svm、vmx 各一次 `test-x86`、`test-x86-linux`、`test-x86-dm`；`make test-linux` 三次；OP-TEE 两项。叠放的三个提交上 `make host-test` 都是 rc = 0，构建 0 警告。这次没有跑 soak |
| RK3588（`stack14/board/`，Linux 镜像上电一次） | 通过：两个 Linux VM 到 shell，VM1 的直通网卡发 200 个包，中断照常。只算回归：没有走到改过的那行日志；接收仍没有测 |
| 关卡② | 通过。产品只改一行日志；审查后改的两处（页池 4–10 页、静态 VM 的复位）看过代码，变异、长跑、构建都在改后重跑过，没有再次独立审查 |

仍没有的：改过的日志在真有只读 RAM 时没有打印过，QEMU 只看到“SMMU 拒绝”那一次；VM1 重启时有设备的情形不在这个模型里（静态 VM 的设备域不在模型内）。
