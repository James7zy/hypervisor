# SMMUv3：配置表和寄存器的写入次序

- 状态：已实现；独立审查 PASS，共用门禁通过。RK3588 是同批回归，第 2 轮有一步失败，与本片无关，见“结果”
- 基线：e65831d4，行号按基线；`S:` 是 `hypervisor/arch/arm64/iommu/smmuv3.c`
- 来源：[IOMMU 表写入次序](2026-12-28-iommu-table-order.md) 里“STE 的半新半旧（不改）”；有界等待 spec 的已知缺口 1（`GBPA`）
- 提交：b06d2c01（D1）、b169ae4b（D2）、bb780970（D3）、8021ec26（测试），叠在 b697c101 上
- 规范：读了原文 **IHI 0070 H.a**（2026-03）。§ 是它的节号
- 原型（一次性，不提交）：`hv-artifacts/rk3588-gates/smmugaps/arch/proto/`：`t.c` 模型、`sketch.diff` 草图、`run1.log`、`run2.log`、`mut.log`
- 日志：`rk3588-gates/smmugaps/` 的 `red/`、`green/`（叠放前的提交）、`review.md`；共用门禁和上板在 `rk3588-gates/stack7/` 的 `gate/`、`board/`

证据等级：**规范**＝读过原文；**模型**＝驱动源码在 host 模型上跑出；**读**＝读代码；**推断**＝没有观察到。

## 结论

| # | 问题 | 裁定 | 现在走得到吗 |
|---|---|---|---|
| D1 | attach 改字 1–7 后没有 `CFGI_STE` + `CMD_SYNC` 就写字 0 | **修** | 要求设备在 attach 的几微秒里发 DMA。已知的板子和用法都不会（读）；固件留下 bus master 的设备首次交出时会 |
| D2 | `GBPA` 不应答时不打印就继续；写之前也没等上一次更新完成 | **修**：拒绝直通 | 只有硬件坏了，或前一个使用者的更新还没完成 |
| D3 | 读完事件记录到写 `EVENTQ_CONS` 之间没有读屏障 | **修**，一行 | 只影响诊断：队列满时可能报错设备或地址 |
| — | 其余写入 | 已正确，或有理由地接受，见下表 | — |

三处都没有在硬件或 QEMU 上观察到。D1 是协议缺陷，不是已知可利用的漏洞；上一片不改的理由是“走不到，不值一轮门禁”，这次与 D2 合成一轮。

基线上新测试失败 6 项，修复后全部通过；70 个变异里 67 个被杀，3 个存活并已接受。结果见“验收”和“结果”。

## 写入清单

| 写什么，在哪 | 体系要求（规范） | 现在（读） | 裁定 |
|---|---|---|---|
| **STE，abort → S2**，`S:336-341` | 单元可随时取可达的 STE，可只缓存一部分，64 位双字之间不保证次序（§3.21.3）。先写其余字，DSB，`CFGI`，`SYNC` 等完，再写字 0，再 `CFGI`、`SYNC`（§3.21.3.1 第 2–7 步） | 少了中间那次 `CFGI` + `SYNC` | **修 D1** |
| STE，S2 → abort，`S:352-354` | 单个双字可以直接改，再 `CFGI` + `SYNC`（§3.21.3） | 只写字 0，然后 `CFGI` + `SYNC` | 已正确 |
| STE，S2 → S2 | 要先置为无效 | 不发生：`iommu.c:108` 拒绝已有主人的设备 | 不适用 |
| L2 流表页、L1 描述符，`S:318-323` | 不可达的结构可以先整个填好，再让指针可见；改了描述符要失效（§3.21.3） | 填满 abort，`dsb`，写 L1，`CFGI_ALL` + `SYNC` | 已正确 |
| CD | — | 没有：只用第二级 | 不适用 |
| `STRTAB_BASE`、`_CFG`、`CR1`、`CR2`，`S:216-219` | `CR0ACK` 里对应的使能为 0 时才能写（§6.3） | 在 `cr0_set(0)` 应答之后 | 已正确 |
| 命令、事件队列的基址和指针，`S:220-225` | 同上 | 同上 | 已正确 |
| 启用次序，`S:227-233` | 表和队列就绪，`CMDQEN`，全部失效，`SMMUEN`（§3.11） | 一致，逐步等 `CR0ACK` | 已正确 |
| **`GBPA`**，`S:208-210` | `Update` = 0 时才能写，写时置 `Update`，等它清零才生效（§6.3.15.1）；`SMMUEN` = 0 时由 `ABORT` 决定旁路还是中止（§3.11） | 不先等；到期继续 | **修 D2** |
| 命令入队，`S:104-113` | `PROD` 可见时命令已可见（§3.5.2） | 写命令，`dsb st`，写 `PROD` | 已正确；这个 `dsb` 也覆盖之前的 STE 写入 |
| `CMD_SYNC` 完成，`S:118-133` | 被消费时，之前的失效都已完成（§4.3.11） | 等 `CONS` 越过它；错误或超时停机 | 已正确 |
| **事件出队**，`S:152-175` | 单元不覆盖未消费的记录（§3.5.3），所以 `CONS` 必须在读完之后可见（由此推出；Linux 用 `__iomb()`） | `PROD` 之后有 `dsb ld`，`CONS` 之前没有 | **修 D3** |
| 事件溢出，`S:171-175` | `OVACKFLG` 写成读到的 `OVFLG`（§7.4） | 一致，只告知一次 | 已正确 |
| 中断，`IRQ_CTRL` | 复位为 0（§6.3.17） | 不用中断，也不写它 | 接受，见已知缺口 1 |
| `GERROR` | `CMDQ_ERR` 要写 `GERRORN` 才清，与 `CMDQEN` 无关（§6.3，`CMDQ_CONS`） | 启动时不清旧错误；第一次 `sync` 会打印并停机 | 接受，见已知缺口 2 |
| 关闭路径 | — | 没有：复位都是整机复位 | 不适用 |
| 域页表与 `TLBI` | — | 上一片已核对：detach，`TLBI` + `SYNC`，再释放表页 | 已正确 |

字 0 用普通 `u64` 写，没有 `volatile`。已反汇编：是一条 `str x1, [x19]`。

### 设备在换 STE 的时候能发 DMA 吗（读）

| 时机 | bus master | 后果 |
|---|---|---|
| 再次交出（`HC_DEV_DEASSIGN` 之后再 `HC_DEV_ASSIGN`、VM 重建） | 关：`pci_vdev_quiesce` 先关再复位（`pci_vdev.c:988`），然后才 `iommu_release`（`pt_pci.c:431-437`、`vm_lifecycle.c:312-313`） | 没有 DMA |
| **首次交出**，`take`（`pt_pci.c:215`） | **固件留下什么就是什么**：`pci.c:205` 扫描后写回原来的命令字，`pci_vdev_assign` 也不关 | 可能有。QEMU 没有固件；RK3588 的链路由 hypervisor 拉起。所以现在是关的。2026-12-28 补：`pci_scan` 现在一律关掉它，见已知缺口 3 |
| 失败后挡住，`block_all`（`iommu.c:74`） | **开** | S2 → abort，只改一个字，安全 |
| guest 重启 | 关，设备不换主 | STE 不变 |

**真的撞上时**：单元可能用新的字 0 配旧的字 1–7。首次交出时旧值是 0，第二级表根就是物理地址 0；再次交出时旧值是上一个域的根，那一页可能已属于别的 VM。更糟的是，`CFGI_STE` 不清 TLB：若新 VMID 配上了旧根，错误的翻译会以新 VMID 留在 TLB 里，attach 返回后仍有效（推断，由规范推出）。

### 别人怎么做（读）

| 项目 | STE | `GBPA` |
|---|---|---|
| Linux 6.12 | `arm_smmu_write_entry`：先写当前配置不用的字，`CFGI` + `SYNC`；写关键字，`CFGI` + `SYNC`。要改两个以上在用的字时先置 V = 0 | 先等 `Update` = 0，写，再等。超时只打印，复位流程不看返回值 |
| Xen | “写字 0 以外的，sync，写字 0，sync” | 同 Linux |
| Gunyah | 先置 V = 0，`CFGI` + `SYNC`，再填 | 不设上限地等 |
| xvisor、bao | 只有 SMMU v1/v2：流的配置是寄存器，没有内存里的 STE，不可比 | — |

## 设计

只改 `smmuv3.c`，约 30 行。提交的代码与 `sketch.diff` 相同，只有拒绝时的打印多了后半句（审查 m2）。

1. **D1**：新增文件内函数 `ste_sync(dev)` = `CFGI_STE` + `sync()`，三处用它：attach 写完字 1–7 之后（替换那里的 `publish()`）、写完字 0 之后、detach。不必先置 V = 0：旧配置是 abort，字 1–7 被忽略（§5.2.1，只有 CONT 例外，这里恒为 0），中间状态仍是有效的 abort。
2. **D2**：把 `cr0_set` 的轮询抽成 `settles(寄存器, 掩码, 值)`，上限仍是 100 万次读。`gbpa_abort()`：等 `Update` = 0，写，再等。失败就走已有的 `stuck`，**而且在动 `CR0` 之前**。打印改为 `GBPA or CR0 not acknowledged, no DMA passthrough, unassigned devices not restricted`。
3. **D3**：写 `EVENTQ_CONS` 之前加 `dsb ld`。

```mermaid
sequenceDiagram
    participant H as iommu_arch_attach
    participant M as STE（内存）
    participant S as SMMU
    Note over M,S: STE 是 abort，单元可能缓存了它的任意几个字
    H->>M: 写字 1–7（根、VMID、格式）
    H->>S: dsb，CFGI_STE，CMD_SYNC（新增）
    S-->>H: 完成：旧的字 1–7 不在缓存，也不在途中
    H->>M: 写字 0：Config = S2
    H->>S: dsb，CFGI_STE，CMD_SYNC
    Note over S: 此刻可能用旧字 0（abort）或新字 0，字 1–7 都是新的
    S-->>H: 完成：翻译已生效
```

**拒绝之后系统怎样**：启动继续。配置了直通设备的 VM 建不起来，会多出两行：`PCI … not assigned`，和一行通用的 `[hv] BUG: VM1 arch init failed; VM left OFF`（`vm.c:119`，任何 VM 建不起来都打印）。其他 VM 照常跑。

**D2 的取舍**：拒绝之后单元保持原样，没有分给 VM 的设备不受它限制，与没有 SMMU 的板子相同；继续的话，若 `SMMUEN` 随后成功，它们反而会被挡住。仍选拒绝：握手失败的单元不该拿来隔离 guest 控制的 DMA，而且不清 `CR0`，寄存器就保持固件留下的样子。**这不是可以依靠的保护**：固件的流表可能在后来分给 guest 的 RAM 里，guest 能改写它。`CR0` 卡住时已是同样的处理。

**模式**：沿用“有界等待，失败即拒绝”，不需要 GoF 模式。

| 放弃的方案 | 理由 |
|---|---|
| 照搬 Linux 的 `write_entry` | 只有两种转换，用不到通用的比较逻辑 |
| 先置 V = 0 | 多一次 `SYNC`，而且会把 abort 变成 `C_BAD_STE` 事件 |
| attach 之后加 `TLBI` | 只能事后清理；D1 之后不会产生错误的条目 |
| detach 时清掉字 1–7 | 旧字 0 仍在缓存时会造出新的混合 |
| 只打印，继续（Linux） | 见上 |
| 在 `take` 里先关 bus master | 是另一层的问题，见已知缺口 3；也代替不了规范要求的次序 |

## 范围

- **做**：`smmuv3.c`；新增 `tests/host/smmuv3_order_test.c`、`smmuv3_order_fake.h`；Makefile 接入 `host-test`。
- **不做**：已知缺口各项、SMMU 中断、vGIC、`ptdev.c`、`common/`、x86。

## 验收

host 测试编译产品的 `smmuv3.c`、`smmuv3_tbl.c`、`s2_table.c`、`pgpool.c`，做法同 `gic_v3_test`：用 `-fsanitize=thread` 插桩但不链接 libtsan，每次访问先进测试的回调；`dsb` 换成回调。表和寄存器用 `mmap` 放在板级地址上。

模型：每个 STE 双字有一个“单元可能持有的值”的集合。写入就加入新值；`dsb st` 使之前的写入进内存；`CFGI` 只在随后的 `SYNC` 完成时，把集合收成内存里的值。每条命令要等驱动轮询 `CONS` 满 1000 次才执行，所以不等待的 `SYNC`，或不看 `CONS`、只固定读几次的等待，都不起作用（审查 m1）。TLB 不在模型里，未插桩的产品里编译器怎样重排也不在。

| # | 条件与期望 | 基线 | 修复后 | 怎样会假通过 |
|---|---|---|---|---|
| A1 | 首次 attach：只要字 0 的集合里有 S2，字 1–7 就各只有一个值 | **FAIL** | PASS | 只在返回后查；或单元只在 DMA 时整项读取（`stage2_race_test` 现在就是这样） |
| A2 | VM1 attach、detach，再给 VM2：同 A1。同页另一个设备不受影响 | **FAIL** | PASS | 两次用同一个 VM，新旧值相同 |
| A3 | attach、detach 返回时，每个字都只剩一个值，且配置正确 | PASS | PASS | 只看内存，不看集合 |
| A4 | L1 描述符生效时，整页 STE 已进内存 | PASS | PASS | 表页池初值为 0，看着就是无效。**池要预填成像 S2 的值（字 0 = 0xD）** |
| A5 | `GBPA` 卡住，`SMMUEN` 原为 1：不写 `CR0`；一行 `no DMA passthrough`；`present()` 为假；`iommu_arch_attach`、`iommu_arch_map` 返回 -1，`GBPA` 事后才应答也一样 | **FAIL** | PASS | 只查 `present()`：先清 `CR0` 再拒绝也会过 |
| A6 | 同上，`SMMUEN` 原为 0 | **FAIL** | PASS | — |
| A7 | `GBPA`、`CR0ACK` 过 1000 次访问才应答，`SMMUEN` 原为 1 或 0：正常启用，且 `CR0` 清零时 `ABORT` 已生效 | PASS | PASS | 没有它，上限为 0 也能过 A5 |
| A8 | 进入时 `Update` 已为 1，稍后清零：清零之前不写 `GBPA`。一直不清零：拒绝，同 A5 | **FAIL** | PASS | 替身接受 `Update` = 1 时的写入 |
| A9 | `CR0` 的某一位卡住（`SMMUEN` 清不掉或置不上，`CMDQEN`、`EVENTQEN` 置不上）：仍拒绝，一行打印 | PASS | PASS | — |
| A10 | 最后一次读事件记录与写 `EVENTQ_CONS` 之间有读屏障 | **FAIL** | PASS | 把 `dsb st` 也算上；或队列是空的，没读过记录 |

**怎样让 `GBPA` 卡住**：替身在写入后不清 `Update`（位 31），读回一直是 1。`Update` 必须由访问次数推进，不能用另一个线程，也不能只在某个函数里清。QEMU 做不到：它同步完成，读回恒为 0。

**一次性 QEMU 检查**（不提交，`green/refuse.diff`）：把 `gbpa_abort` 第二次等待换成等 `IDR0` 的位 0（恒为 1），跑 `test-qemu-smmu`。用例如期失败：新的打印行出现，VM1 的设备被拒绝，VM1 不启动，VM0 跑完（`green/refuse.log`，用的是加长之前的打印）。关卡①写的“没有 `BUG` 行”不对，会有上面那行通用的。这次 VM0 里没有分配的设备仍被中止，因为 QEMU 里 `ABORT` 其实已经生效；真卡住时不能这样指望。

## 变异

`stack7/gate/mutants-smmu.log`，对最终代码，共 70 个：67 个被杀，3 个存活。其中这 19 个是关卡①定的，全部被杀：

- **D1**：去掉第一次 `ste_sync`；移到字 0 之后；只发 `CFGI` 不 `SYNC`；只 `SYNC` 不 `CFGI`；去掉第二次；去掉 detach 的；StreamID 错；先写字 0。
- **D2**：去掉前一次等待；去掉后一次；不写 `ABORT`；不写 `Update`；放到 `cr0_set(0)` 之后；忽略返回值；上限改成 10 次。
- **D3**：去掉 `dsb ld`；移到写 `CONS` 之后。
- **已正确的部分**：去掉 `cmd` 里的 `dsb st`；去掉写 L1 之前的 `dsb st`。

另外 34 个由测试专家加，也全部被杀：不轮询 `CONS`，不清 L1，启动时少一种失效，超时当成功，拒绝后又写 `CR0`，写错邻居的 STE，等等。审查之后又加 14 个，都被杀：`sync()` 不看 `CONS`，只固定读 1、2、3、5、10、100 或 999 次。

| 存活 | 为什么接受 |
|---|---|
| `CMDQEN` 之前不 `publish` | 等价：第一条命令自己的 `dsb st` 在单元取命令、读流表之前 |
| `l2_add` 发 `CFGI_ALL` 后不 `SYNC` | 等价：attach 紧接着的 `ste_sync` 会等它。D1 之后才成立 |
| `CFGI_STE` 不带 Leaf | 只是失效得更多 |

## 结果

| 项 | 结果 |
|---|---|
| 基线 e65831d4（叠放前的测试） | 恰好 A1、A2、A5、A6、A8、A10 失败；`-O0`、`-O2`、`-O3` 各 50 次，输出相同（`red/levels.log`） |
| 三个修复之后 | 叠放前 0 失败，同样 3 × 50 次；最终提交 11 项 0 失败（`-O2`，`gate/ht-8021ec26.log`） |
| 逐个提交（叠放前） | D1 后剩 A5、A6、A8、A10；D2 后剩 A10；D3 后全过（`green/mut/at-*.log`） |
| 每个提交单独 | qemu_virt、RK3588、x86 SVM / VMX 构建 0 警告，arch 边界检查通过（`gate/builds.sum`）；`make host-test` 在 S 上通过（`gate/sumS`） |
| `make test`（D，修复阶段） | `ALL PASS`，1030 s（`green/mtest.log`）。`d.sum` 里的 rc 值是错的，以日志为准 |
| 独立审查 | PASS，没有阻断或主要问题，4 个次要问题，处理见下表 |
| 共用门禁（D，批次头 b6156e02，tree 4bc4733c） | `make test` `ALL PASS`，1069 s；`make test-linux` × 2 PASS，416 s、477 s；`test-soak` PASS，1801 s；x86 的 SVM、VMX 和 OP-TEE 检查 rc = 0（`gate/sum`、`gate/sumS`）。批次头还含另一片的 3 个提交，它们不改 `arch/arm64/iommu` |
| RK3588，`linux_smmu` 镜像，批次头 | 只是同批回归。SMMU-600 打印 `on`，VM1 的 RTL8125 经它发包（第 2 轮发送完成计数到 9313），没有 `DMA blocked` 或 SMMU 事件。没有测接收。第 1 轮全过；**第 2 轮判 FAILED**：VM0 的 20 次 CPU1 下线、上线 0 失败，但脚本要求串口中断数大于 0，实际是 0。那一片裁定为脚本的判据有误（没有人打字，串口本来就没有中断），不挡合入，见[直通中断的交接](2026-12-28-spi-handover-gaps.md) |

| 审查意见 | 处理 |
|---|---|
| m1 模型每次轮询就执行一条命令，固定读两次 `CONS` 的 `sync()` 也能通过 | 8021ec26：每条命令要 1000 次轮询；另加 14 个变异 |
| m2 拒绝时的打印没说未分配的设备不受限 | b169ae4b：打印加后半句 |
| m3 “固件留下的保护仍在”说得过头 | b169ae4b 的提交说明、本文、ADR-0043 改写 |
| m4 测试文件头漏了 `s2_table.c` | 8021ec26：补上 |

### 各门禁能说明什么

| 门禁 | 能说明什么 |
|---|---|
| `make host-test`，含变异 | **唯一**能证明 D1–D3 的证据 |
| `make test` | 回归。`test-qemu-smmu`、`ptreset`、`pfuzz` 真的走 attach 和启用路径 |
| `make test-linux` | 回归：直通、复位、VF 借出，反复 attach / detach |
| RK3588 | 回归：真实的 SMMU-600 上，新的启用和 attach 次序能走完，之后 DMA 正常。**不能证明 D1–D3**：它们防的是竞争和不应答，板上没有制造过。`HV_GUEST=linux` 的镜像不含 `smmuv3.c`，`linux_smmu` 的才含 |

QEMU 在第一次 DMA 时读取并缓存 STE，不会读到一半，也不会主动预取；`GBPA`、`CR0` 立刻应答。所以 QEMU 全绿不能说明 D1、D2 修好了。板上的 SMMU-600 从 2026-12-13 起就跑这个驱动（[RK3588 PCIe 直通](2026-12-10-hv292-rk3588-pcie-pt.md)），同样没有出现过这三个缺陷，也就证明不了修复。

## 已知缺口（不在本片）

1. 固件若留下 `IRQ_CTRL` 使能和 MSI 地址，单元仍会往那里写。重做条件：某块板的固件会打开 SMMU，或本驱动开始用中断。
2. 固件若留下未确认的 `CMDQ_ERR`，启动会打印并停机。安全但起不来；条件同上。
3. `pci_vdev_assign` 首次交出设备时不关 bus master，也不复位。固件启动的 DMA 会在 attach 后落进新主人自己的 RAM；不越过隔离。建议单独一片，在 `common/pci`，x86 的交出次序相同（读，`vm_x86.c:236-238`）。
   **2026-12-28 补：bus master 已修**，在 `pci_scan` 里关，三个架构共用，见[直通交接的三个小缺口](2026-12-28-passthrough-release-gaps.md)第 3 节。首次交出仍不复位，是那一片的已知缺口（**后续**：已修，见[首次交出也复位](2026-12-28-first-handover-reset.md)）。D1 的次序照旧需要：它是规范的要求，不靠设备安静。
4. `GERROR` 的其他位（如事件队列写入失败）没有人看，只影响诊断。
