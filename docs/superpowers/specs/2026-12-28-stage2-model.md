# 二级页表的参考映射随机测试

- 状态：RED、GREEN 完成；独立审查 PASS；共用门禁、RK3588 通过；关卡② 通过（Quality 环架构师，2026-12-28）
- 提交：D1 `bbe5c1d5`、D2 `2933c2eb`、测试 `c57a8604`（叠在 develop 0e15351a 和切片 wfxjump 上；开发分支上是 d0e7064c、1a5e9307、15e3620b）
- 基线：da86c677，行号按基线
- 证据：`hv-artifacts/rk3588-gates/s2model/`，结果在 `red/`、`green/`，审查在 `review.md`，共用门禁和开发板在 `rk3588-gates/stack12/{gate,board}`，设计阶段的在 `arch/`：原型 `p1.c`（系统层）、`p2.c`（表层；`p2fix.c` 用于修复后的接口），试改 `fix.diff`，变异 `mut.py`、`mutA.log`、`mutB.log`，长跑 `p1.long`、`p2.long`，D1 复现 `amd_case.c`、`amd_case.log`，耗时 `bench.c`

证据等级：**实测**＝产品代码在 host 上跑出来；**源码**＝读代码得出；**推断**＝没有观察到。两处缺陷都没有在 QEMU 或开发板上复现过。

## 结论

- **arm64 的 Stage-2、它上面的公共层、SMMU 域：没有发现缺陷。** 提交的系统层测试 500 个种子 × 4000 步、表层 80 个种子 × 4000 步，全部与参考映射一致；没抓到的变异逐个有解释（见“变异”）。
- **x86 发现两处**：D1 AMD-Vi 会无故挡住设备（已修）；D2 `npt_map` 失败时少报一次失效（潜伏，已修）。
- 切片内容：两处小修复，加一个提交的测试（两个程序）。

## 现有覆盖

| 测试 | 已覆盖 | 缺口 |
|---|---|---|
| `s2_test`、`npt_test`、`ept_test`、`vtd_test`、`amdvi_test` | 每种操作的定向用例、拆块、耗尽、回滚 | 固定的几个地址；没有操作序列；五份走表代码没有用同一个标准比较 |
| `stage2_build_test` | 各板子的初始映射 | 之后的修改 |
| `stage2_race_test` | 真实 hypercall、TLB 模型、并发；页归哪个 VM | 只查“页是不是自己的”，**不查地址对不对、类型和 X 对不对、多映射或少映射**；只有 RW；没有非法参数、MMIO 窗口；没有 TSan 就整个跳过；不可重现 |
| `iommu_order_test` | VT-d、AMD-Vi 的写入次序和缓存 | 直接调后端，不经 `iommu.c`；拒绝的调用只计数，不问该不该拒绝，所以没有看到 D1 |
| `hypercall_test`、`hcall_race_test` | 参数检查、锁 | arch 层是桩 |
| `pgpool_test`、`setway_test` | 分配器；set/way 的状态机 | 走表与真实映射的对照 |

产品里没有脏页跟踪，也没有把页合并回块的代码，所以没有这两项。

## 模型

**表层** `s2_model_test`（单线程，ASan）：同一份参考映射（有序区间：地址、长度、PA、权限、类型）驱动六种格式：
arm64 Stage-2、它的 FWB 格式、NPT、EPT、VT-d、AMD-Vi。
操作：map、unmap、protect、查询、`s2_walk_wb`、整表拆除，含非法参数、1 GB 块、地址上限；页池 5–63 页。每种格式先跑两个定向用例：映一页、撤回、再映同处 2 MB；挂上表页之后页不够的 map。

**系统层** `stage2_model_test`（单线程，无 sanitizer：表在固定 PA 上，ASan 占了那段地址）：
- 真实代码与 `stage2_race_test` 相同：`stage2.c`、`s2_table.c`、`smmuv3.c`、`iommu.c`、`hypercall.c`、`vm_lifecycle.c`；汇编指令同样驱动 TLB 模型。
- 参考映射：每个 VM 每页的 PA、R/W/X、类型。
- 操作：MEM_REGION（含非法参数、跨 2 MB 和 1 GB 线、源地址越界）、create、destroy、start、pause、resume、MMIO 窗口、设备分配与收回、guest 访问、DMA、EL2 查询、set/way 清理。每条指令、每次分配和释放前，pCPU 与设备可能推测走表。
- Service VM 的 RAM 上方紧接 peer 窗口（VM1 的 RAM），否则源地址上界错一页看不出来。

| # | 不变量 | 层 |
|---|---|---|
| I1 | 独立解码的整张表＝参考映射：地址、PA、权限、类型都相等，不多不少，没有多余的描述符位。表层另查 map 之后叶子是地址允许的最大粒度 | 两层 |
| I2 | 返回值等于模型的答案。“页不够”只在分配真的失败过时才允许。AMD-Vi 的 UNMAP 只有切开 2 MB 叶子时才可以拒绝 | 两层 |
| I3 | 失败的调用不改变映射；失败的 map 不留表页。AMD-Vi 例外：由调用方 `block_all` 清空域，测试也这样做 | 两层 |
| I4 | 池里在用的页＝从根走得到的页；不留空表；每页只释放一次，分到的页全 0 | 两层 |
| I5 | 改过已有的表项，或释放过挂上的表页，就必须置 `*flush`；什么都没改的 protect 不许置 | 表层 |
| I6 | hypercall 返回后，任何 pCPU 和 SMMU 的缓存项都与参考映射一致，不指向已释放的表页，SMMU 不留旧的 STE；VTTBR 是调用方自己的 | 系统层 |
| I7 | DM 拉起的 VM 的设备域＝它 RAM 窗口里的映射，**只比地址**：权限一律读写，类型在 SMMU 上一律 Normal WB（写在 `dom_want()` 里；只读页一项后来由 I9 关闭，见已知缺口 1）。设备被挡住，只允许是因为 SMMU 的页池用完 | 系统层 |
| I8 | guest 和 DMA 每次访问的结果（通过、缺页、拒绝）、EL2 查询、清理的页数都等于参考映射；一次清理不超过 2 MB | 系统层 |

## 发现

| # | 位置 | 现象与代价 | 谁能触发 | 等级 | 裁定 |
|---|---|---|---|---|---|
| **D1** AMD-Vi 的空表挡住 2 MB 映射 | `amdvi_tbl.c:68` `amdvi_pt_unmap` 不回收空表；`:44` `map_leaf` 看到表就当作“已映射” | 某个 2 MB 范围先有 4 KB 映射并全部撤回，再 MAP 一个对齐的 2 MB：域跟不上，`block_all` **挡住这个 VM 的全部设备并清空域**，而 hypercall 返回成功。直到收回再分配才恢复。空表还占着页池。不破坏隔离 | 只有 Service VM：对带直通设备的 DM VM 的 RAM 先撤后映（HSM `UNSET_MEMSEG` 再 `SET_MEMSEG`，或直接 hypercall）。仓库里的 DM 运行中不撤 RAM（源码；ivshmem 会撤，但它在 MMIO 窗口，域不跟） | 实测：真实 `iommu.c` + `amdvi_tbl.c`（`amd_case.log`）；六种格式里只有它这样 | **产品缺陷，已修** |
| **D2** `npt_map` 失败时少报失效 | `npt.c:162` 回滚后 `reclaim_path` 释放挂上过的表页，不置 `*flush`。`s2_table.c:195` 在 2026-12-27 修过同一处，`npt.c` 开头写明共同算法的修复要进两份 | 今天无害：NPT、EPT 的目标没有 vCPU 在 guest 里，没有人走这些表（推断）；VT-d 不看这个标志，总是失效（`vtd.c:438`，源码） | 无 | 实测（表层）；无害是源码加推断 | **潜伏，已修**：免得以后哪个调用方相信这个标志 |

修复前的 D1：

```mermaid
sequenceDiagram
    participant S as Service VM
    participant H as hypercall.c
    participant I as iommu.c
    participant A as amdvi_tbl.c（域）
    S->>H: MAP 一页 4 KB
    H->>I: iommu_vm_map
    I->>A: 建 1 级表，写一项
    S->>H: UNMAP 这一页
    I->>A: 清掉这项，空表留下
    S->>H: MAP 同一处 2 MB，PA 对齐
    I->>A: map_leaf：这里是表，返回 EINVAL
    I->>I: block_all：设备全部挡住，域清空
    H-->>S: HC_OK
```

原型里看着像缺陷、其实是模型的错：页不够先于“已映射”被发现时返回 EBUSY（合法）；设备是否被挡住要按设备记，不是按 VM。

## 修复

1. **D1**：`amdvi_pt_unmap` 每清一个叶子，就自下而上把走到它的空表还给池，次序和 `s2_unmap`、`npt_unmap` 一样。
   - 用循环，不用试改里的递归 `reclaim_path`（C-FN-19 禁止递归）：下行时在 `link[]` 里记下指向每一级表的表项，再逐级往上，遇到非空的表就停。
   - 多收一个 `pool` 参数；产品里的调用方只有 `amd_iommu.c` 的 `iommu_arch_unmap`。
   - 设备可能在运行：先清父项再还页，还回的页在再次分配之前一直是 0；unmap 不分配，`iommu_arch_unmap` 返回前失效整个域（S 和 PDE 置位，含缓存的目录项）并等它完成，全程在 `iommu_lock` 内，所以页在失效之前分不出去（源码；目录项一条依据规范 48882 的检索摘录，没有打开原文）。去掉 PDE 位，或去掉 unmap 的失效，`iommu_order_amd_test` 都失败（实测）。
   - 部分撤回 2 MB 叶子仍返回 EINVAL，行为不变（已知缺口 2）。
   - `amdvi_tbl.h` 里“空表留到拆除”的注释随之改。`amdvi_test.c:60` 断言了旧行为（撤回后仍是 4 页），改成 3 页；其余断言不变。
2. **D2**：`npt_map` 的失败分支比较回滚（`npt_unmap` 加 `reclaim_path`）前后的 `pg_pool_used()`，变了就置 `*flush`。没有释放页的失败仍不置，`npt_test` 原有的断言不用改。

不引入设计模式：都是现有函数里的补充。

放弃的方案：
- D1 遇到表就改用 4 KB 映射：只要两行，但空表继续占池，逐页撤回、再映射别处时仍会用完页而挡住设备。
- D1 在 `map_leaf` 里换掉空表：同一次 map 里释放的页可能在失效之前又被分出去。
- D2 像 `s2_map` 那样无条件置位：正确，但要改 `npt_test` 的既有断言，换来的只是多余的失效。
- D2 只写注释：测试要为它留例外。
- 把随机模型并进 `stage2_race_test`：没有 TSan 就跳过，也不可重现。

## 范围

范围内：上面两处修复，两个 host 程序，受影响的注释和一行断言。
范围外：`common/pci`（切片 firstreset）；调度器、vPSCI、生命周期、vwdt（切片 lifemodel）；弱内存序；DM 与 HSM。新发现记为已知缺口，不追加。

## 验收标准

程序放在 `tests/host/`，进 `make host-test`。两个程序都用环境变量 `S2MODEL_SEED`、`S2MODEL_SEEDS`、`S2MODEL_STEPS`，表层另有 `S2MODEL_FMT`（`s2`、`s2fwb`、`npt`、`ept`、`vtd`、`amdvi`）。失败时打印种子、步数、操作和不变量。

| # | 标准 | 怎样会假通过，怎样排除 |
|---|---|---|
| A1 | 默认参数通过；`make host-test` 增加的运行时间合计不超过 2 s（本机，单线程，不含编译） | 步数太少：A3、A6 用同样的默认参数 |
| A2 | 同一种子两次运行的输出逐字节相同 | 只打印 ok：输出要含每种操作的成功、拒绝、页不够次数 |
| A3 | 测试放到 da86c677 的产品代码上，默认参数下：NPT、EPT、VT-d 报 D2，AMD-Vi 报 D1；arm64 两种格式和系统层通过。`amdvi_pt_unmap` 的参数不同，基线上用一行适配 | 编译失败也算“失败”：必须看到 I5（D2）和 I2、I4（D1）的报错行。只修一处时另一处仍要报 |
| A4 | 定向断言：`amdvi_test` 映一页、撤回、再映同处 2 MB，成功且页数正确；`npt_test` 中间级用完页，map 失败且 `*flush` 为真，映射和页数不变。修复前都失败 | 用例没走到：先断言空表确实建过，失败码确是 `NPT_ENOMEM` |
| A5 | 长跑（手动）：表层 80 个种子 × 4000 步，系统层 500 个种子 × 4000 步，全部通过 | 操作大多被拒绝：每种操作的成功和“页不够”、1 GB 块拆分、设备被挡住、写只读页被拒，次数都不为 0，否则测试自己失败。SMMU 池 10 页时设备被挡住出现得少，6 页时常见，RED 让一部分种子的池更小 |
| A6 | 下表“必须抓到”的全部抓到 | 变异没生效：先确认替换恰好一处且能构建 |
| A7 | 原有 host 测试除 `amdvi_test.c:60` 外不改期望值，全部通过；`stage2_race_test` 拆出头文件后，15 个定向用例和随机轮照常通过 | 拆分时丢了检查：用它自己的变异 m2、m3（见其 spec）复查 |

**变异**（设计阶段的 55 个；默认＝表层每种格式 3 个种子 × 1000 步，系统层 25 × 1000 步）：

| 类别 | 变异 |
|---|---|
| 必须抓到，默认参数，表层 | s2：不回滚；忽略 PA 对齐；1 GB 不看长度；覆盖已有映射；1 GB 拆块步长错；拆块丢 XN、不置 flush、只拆起点；不查整段已映射；unmap 不置 flush、不回收 L3、不回收 L2；回收后留着父项、只看半张表；protect 不置 flush、不改 XN；`lookup_ram` 收只读页；`walk_wb` 含设备页、多跳一段；拆除漏一张 L3。NPT：D2 的修复；不回滚；忽略 PA 对齐；拆块丢属性、留着 PS；不回收 PD；protect 不置 flush；写查询放过只读页。EPT：设备页不设 IPAT。AMD-Vi：D1 的修复；部分撤回清掉整块 |
| 必须抓到，默认参数，系统层 | `s2_map` 失败不置 flush、不回收空表；`stage2.c`：失败时不失效、失效错的 VMID、只做本地失效、不恢复 VTTBR、销毁不失效、丢根页；hypercall：不撤前缀、少撤一页、源上界错一页、改运行中的 VM、不查窗口、撤页不告诉设备、映页不告诉设备；`iommu.c`：不裁剪、忽略失败、遇空洞就停；SMMU：unmap 不失效、域只读；页池：不清零 |
| 必须抓到，长跑 | `iommu.c` 的 run 不查 PA 连续（系统层 60 个种子 × 4000 步） |
| 等价，不要求 | 见下表前两行 |

对提交的代码重跑（`green/mutants.log`）：上面 55 个、RED 加的 36 个、GREEN 加的 3 个，共 94 个，抓到 89 个，其中 1 个只在长跑里。两个模型都放过的 5 个，长跑也放过：

| 变异 | 为什么放过 |
|---|---|
| `hypercall.c` 的 run 不查 PA 连续 | 等价：Service VM 的 RAM 总是连续的（源码） |
| SMMU map 失败时不失效 | 等价：之后的 `block_all` 会做整域失效（源码） |
| `stage2_init` 不失效 | 多余的一道：VM 销毁时已失效，vCPU 首次 load 又做本地失效（源码）。模型里观察不到差别；冷启动时 TLB 里的旧内容不在模型里 |
| `hypercall.c` 收下内存类型 3 | 第二道检查挡住：`s2_attr_from_prot` 也拒绝它，返回值相同（源码） |
| `npt_map` 失败时总置 `*flush` | 只是多一次失效，模型不管；`npt_test` 的断言会失败（实测） |

## 门禁

- `make host-test`。
- x86（两处修复都在这里）：`make X86=svm test-x86`、`X86=vmx test-x86`、两种的 `test-x86-linux`、`test-x86-dm`。
- arm64：产品源码不变，合入前比较 `hypervisor.bin` 与基线逐字节相同；`make test`、`make test-linux` 随叠放门禁跑。RK3588 按常规跑一次启动回归，对这两处修复不说明什么。
- QEMU 只在 D 上跑。

## 结果

| 项 | 结果 |
|---|---|
| A1 时间 | `make host-test` 多 0.76 s + 0.78 s = 1.54 s |
| A2 可重现 | 两个程序各跑 10 次，输出相同；换种子各跑 50 次，全过（`red/fix-50runs.log`） |
| A3 基线 | 六种格式里四种失败：NPT、EPT、VT-d 报 I5，AMD-Vi 报 I4 和 I2；arm64 两种格式和系统层通过（`red/base-*.log`）。只修一处，另一处仍报 |
| A4 定向断言 | 基线上失败，修复后通过 |
| A5 长跑 | 表层 80 × 4000（95 s）、系统层 500 × 4000（62 s）通过（`green/long-*.log`） |
| A6 变异 | 见上 |
| A7 原有测试 | 三个提交各自构建四种配置（qemu_virt、rk3588、svm、vmx），0 警告；D1、D2、测试提交上 `make host-test` 都是 rc = 0（`green/builds.sum`）。`stage2_race_test` 的 15 个定向用例和随机轮通过，m2、m3 仍被抓到 |
| D1 复现 | 修复后 MAP 2 MB：设备仍接着，域 3 页（`green/amd_case.log`）；基线是设备被挡住、0 页 |
| arm64 镜像 | qemu_virt、rk3588 的 `hypervisor.bin` 与基线逐字节相同 |
| QEMU（D，各一次） | `X86=svm test-x86`、`X86=vmx test-x86`、`X86=svm test-x86-dm` 通过（`green/qemu.sum`）。没有查过其中有没有场景走到 D1 的序列，只算回归 |
| 独立审查 | PASS，三条 minor：AMD-Vi 撤页的耗时（写进已知缺口 4）；本文两处过时（已改）；两个模型都不看 `VTCR_EL2`（写进系统层测试的文件头和已知缺口 6） |
| 共用门禁（c57a8604，`stack12/gate/sum`、`sumH`） | 全部通过：`make test`；svm、vmx 各一次 `test-x86`、`test-x86-linux`、`test-x86-dm`；`make test-linux` 三次；soak；OP-TEE 四项。每个提交上 `make host-test` rc = 0、0 警告。换种子的长跑（表层 5000–5079、系统层 7000–7499，各 4000 步）通过；变异重跑仍是 94 个抓到 89 个，放过的还是那 5 个 |
| 中断后重跑 | `X86=vmx test-x86-linux` 和一次 `test-linux` 第一次是 rc = 255：到 D 的网络断了（`mon.out` 记下连接被关闭），已有的输出里没有 FAIL（`netdrop-*.log`）。后来因用户暂停，又手工停了两次 `test-linux`（`paused-*.log`）。都从头重跑并通过 |
| RK3588 | 一次断电启动的回归，通过（`stack12/board/`）。镜像在叠放的五个提交上逐字节相同，所以对这两处修复不说明什么 |

## RED 与 GREEN

- **RED**：
  1. `stage2_race_test.c` 里的 TLB / SMMU 模型、页池包装、胶水和 `setup` 移进 `stage2_hw_model.h`，两个程序共用。不是逐字照搬：`own[]` 和 `dma()` 留在并发测试里，`own_ok()` 改为由使用者定义，加了 `VM0_MORE`，改了一处 perror 文字；检查不变。
  2. 按原型重写两个程序，不提交原型。
  3. A4 的两处定向断言。测试只有一个提交。
- **GREEN**：两个修复提交，D1、D2 各一，每个都能单独构建并通过 host-test；测试提交放最后，因为它在基线上是红的。A4 的定向断言和 `amdvi_test` 的改动随各自的修复提交。

## 已知缺口

1. **设备域只跟地址，不跟权限和类型**（`iommu.c` 只镜像地址，三个后端都是这样）：
   - 没有 W 的 MAP，和 PROTECT 一样，在域里仍是读写（`hypercall.c` 的 `shortcut:` 只提到 PROTECT）。Service VM 若把自己的一页只读地给 VM，那个 VM 的直通设备能写它。
   - RAM 窗口里的 Device 或 Non-cacheable 页，在 SMMU 域里是 Normal WB；VT-d、AMD-Vi 的域不带类型。设备和 guest 看同一页的属性不同，可能读到旧数据（推断）。
   - 域的内容在 SMMU 上实测；VT-d、AMD-Vi 按源码。默认参数下 DMA 碰到这两种页 595 次和 951 次，测试单独计数。
   - HSM 只发 RWX、WB（源码），要直接发 hypercall 才走得到。改它要动三个后端；跟随 PROTECT 还落在[拆块 spec](2026-12-28-stage2-live-split.md) 的重做条件 2 上。改了之后 I7 会失败，这是有意的：同时改 `dom_want()`。
   - **2026-12-28 已裁定**（[VM 只读的页和它的直通设备](2026-12-28-dma-permissions.md)）：只读页与直通设备互斥，后来的一方得到 EBUSY，模型加了不变量 I9；类型不进域是规则，不是缺陷。
2. **切开 AMD-Vi 的 2 MB 叶子**：对带直通设备的 DM VM 部分 UNMAP 一块 2 MB，仍会挡住它的全部设备而 hypercall 返回 HC_OK，现象与 D1 相同。这是写明的行为（ADR-0043 的降级），本片不改。**2026-12-28 已裁定**：不改代码，后果写进 `hypercall.h`（[spec](2026-12-28-dma-permissions.md) 的 F3）。
3. **PA 上限**：`s2_map` 收 2^48 以下的 PA，而 `VTCR_EL2.PS` 是 40 位；测试的参考映射用同一个上限，所以看不出来。现在的调用方只传检查过的 PA（源码）。 **2026-12-29 关闭，不是缺陷**：没有调用方送得进这样的 PA，硬件也以地址大小错误拒绝访问（[arm-guest-visible-gaps](2026-12-29-arm-guest-visible-gaps.md) 第 3 节）。
4. **大范围 UNMAP 的耗时**：每撤一页 4 KB 都从头扫一遍所在的表，全程持表锁。D1 修复后 AMD-Vi 的域也是这样，持 `iommu_lock`，在 CPU 的表之外再扫一遍：审查在本机实测 `amdvi_pt_unmap`，128 MB 从 0.10 ms 变成 3.7 ms，480 MB 从 0.37 ms 变成 10 ms；这时若有设备故障，`iommu_fault_count` 要等同一把锁（源码）。Stage-2 本机实测 128 MB 约 4 ms，480 MB 约 15 ms，PROTECT 是 0.3 ms、0.7 ms（`bench.c`）；A55 上更慢（推断）。DM 的正常路径是 destroy，不受影响。改法：离开一张表时才检查它是否空，`s2_table.c`、`npt.c`、`amdvi_tbl.c` 一起改。
5. 没有随机覆盖（VM 复位和 VM1 重启已由[后续切片](2026-12-28-dma-permissions.md)补上，不变量 I10）：`svm.c`、`vmx.c`、`vtd.c`、`amd_iommu.c` 的胶水（只有表层）；静态 VM 的设备域；PCI BAR 和平台设备的映射；系统层的 FWB 和 1 GB 块。
6. 模型是顺序一致的，弱内存序看不到；TLB 模型不管 X，只在表里查；两个模型都不看 `VTCR_EL2`，PA 位数或起始级写错看不出来（审查实测：改成 32 位 PA，所跑的 host 测试全过）；系统层不能带 ASan；`guest/vm.c` 的胶水仍是测试里的副本。
