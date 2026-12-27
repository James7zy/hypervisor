# PCI 配置空间的双 VM 随机测试

- 状态：完成
- Jira：HV-8（追踪与安全）

## 问题

直通设备的配置空间读写由 EL2 截获：一部分直接写到硬件，一部分模拟。持有 PF 的 VM 和借走 VF 的 VM 共享同一个设备的状态。
漏过滤一个字段，guest 就能移动 BAR、把 MSI 指到任意地址，或关掉别的 VM 正在用的 VF。
`pt_pci.c`、`pci.c`、`pci_vdev.c` 只有定向测试；普查把它们排在 guest 可达、没有随机测试的代码第二位（[OP-TEE 中介层随机测试](2026-12-26-optee-med-fuzz.md)的普查一节）。

## 方案

1. host 测试编译真实源文件，配一个像硬件那样动作的假总线：一个带 SR-IOV 的 PF 和它的 VF、一个没有功能复位的普通设备，挂在根端口后面。
2. VM-A 多半持有 PF，VM-B 多半借走 VF；两边随机读写配置空间和 MSI-X 表，中间穿插创建、启动、复位、销毁、分配、收回、INTx。
3. 每一步之后核对硬件状态和每个 VM 能看到、能写到的东西。
4. 找到的缺陷先写定向用例，再修。
5. Linux 门禁加一步：guest 复位自己借到的 VF。

## 不做

- 多线程版本：见已知缺口。
- x86 的配置空间入口（CF8/CFC）。

## 四个缺陷

| # | guest 做什么 | 后果 | 修复 |
|---|---|---|---|
| P1 | 关掉 Memory Space，留着未屏蔽的 MSI-X 向量，然后它的 VM 结束 | 向量带着 hypervisor 的消息留在设备里，绑定已经释放 | 77973984 |
| P2 | 同时用 MSI 和 MSI-X 向量 0 | 两者共用绑定下标 0：向量 0 带着旧消息上线；关 MSI 又释放了向量 0 在用的绑定 | 882a7b55 |
| P3 | 复位自己的功能（FLR、AF FLR、D3hot 到 D0），再由 Linux 恢复 | 影子和绑定还在，恢复写不进消息：MSI 一直关着，MSI-X 向量带着消息 0 上线 | 882a7b55 |
| P4 | 让功能不应答内存：进 D3hot，或刚退出 D3hot、刚做完 FLR | hypervisor 照样读写 MSI-X 表 | cb4832d5 |

P1–P3 只伤持有者自己。三家的重映射表都按设备的请求方 ID 索引（ADR-0044 第 4 条）。设备发出的消息只能命中它自己的表项，表里只有当前持有者的绑定，或者是空的。最坏是持有者自己丢中断，或下一个持有者多收一次中断（推断：按 ADR-0044 的原则，没有用例验证）。

P4 不一样。不应答时的表访问是 Unsupported Request，arm64 上可能在 EL2 变成中止（cb4832d5 的注释写的是“may”）。那样停下的是整个 hypervisor（推断；QEMU 上没有复现）。

### P1：收回时，关了解码的功能留下未屏蔽的向量

- 哪里错：收回时的静默（quiesce）只在功能解码内存时才屏蔽向量，因为 MSI-X 表在 BAR 里。解码关着，它就不碰表。
- 后果：没有功能复位、或复位被跳过的功能，带着 hypervisor 的消息交给下一个持有者。下一个持有者一打开 MSI-X（不需要访问表），设备就发出这条没有绑定的消息。
- 修复（77973984）：有未屏蔽的向量、功能又不解码时，静默先写回 BAR，打开解码、关掉 bus master，再写表；后面的 Command 写再把解码关掉。借出的 VF 一直解码（它的 PF 在借出期间保持 MSE）。cb4832d5 把这段移进 `mask_left()`，并加上 P4 的条件。
- 定向用例 `test_stale_vector`。

### P2：MSI 和 MSI-X 向量 0 共用绑定下标 0

- 哪里错：重绑找到已有绑定（`ptdev_msi_set` 回 0）时不动设备，前提是设备里已经是 hypervisor 的消息。MSI 和 MSI-X 向量 0 都按下标 0 绑定，所以解除向量 0 的屏蔽时找到的是 MSI 的绑定，向量 0 从没写进 hypervisor 的消息。
- 修复（882a7b55）：MSI 用自己的下标 `PCI_MSI_IDX`，排在 MSI-X 的 32 个之后（= 32）。arm64 的 ITS 为此要 6 位 EventID，每个设备的 ITT 1 KB（原来 5 位、512 字节）。x86 的中断重映射原样接受（AMD 的 IRT 每设备 2048 项，下标最大 0xFF）。
- 定向用例 `test_msi_msix_share`。随机测试在种子 1 的第 581 步就撞到它。

### P3：guest 发起的复位之后，影子和绑定还在

- 哪里错：复位把设备的 MSI 和 MSI-X 清掉了，hypervisor 却保留了影子和绑定。恢复写回同样的消息，找到了绑定，按 P2 那条规则不动设备。
- 修复（882a7b55）：`resets()` 在写之前判出复位，同时丢掉影子和这个功能的所有绑定，guest 的恢复重新编程设备。
- 定向用例 `test_guest_reset`：三种复位各一次，再加 Immediate Readiness 下的 FLR 和 AF FLR。

### P4：功能不应答内存时碰它的 MSI-X 表

- 哪里错：hypervisor 只要 Memory Space 开着就读写表。可是 D3hot 里、退出 D3hot 后的 10 ms 内、FLR 后的 100 ms 内，功能不应答内存。被丢掉的屏蔽写又会回到 P1。
- 修复（cb4832d5）：
  - `answers()`：功能解码（Command 不是全 1）、在 D0、并且过了它的 guest 发起的复位或 D3hot 退出，才算应答。电源状态和时间从截获的写里记下（`pm_low`、`ready_at`）。
  - 不应答期间，guest 对表的访问读回全 1，写被丢掉，和功能自己的行为一样。
  - 有 Immediate Readiness（Status 第 0 位）的功能，FLR 之后没有 100 ms 窗口：Linux 的 `pcie_flr`、`pci_af_flr` 这时不等（代码注释）。
  - 静默：功能被 guest 留在 D1–D3hot 就先放回 D0，等完剩下的时间（销毁路径上最多 100 ms），应答了才屏蔽留下的向量。
  - 仍不应答就不碰表。有复位的由复位屏蔽（现在做，或者欠到下一个 VM 之前）。没有复位的标上 `unmasked_left`，不再交给任何 VM（`ponytail:` 注释：到主机重启为止）。
  - PF 不在 D0 时不借出它的 VF（`VM_DEV_EBUSY`）。借出期间 PF 的电源状态是冻结的，而离开 D3hot 可能复位 PF、带走 VF。所以借出 VF 的 PF 在静默时一定在 D0，可以屏蔽。
- 定向用例 `test_not_answering`、`test_lent_pf_reset`、`test_lend_pf_low`（D2、D3hot 各一次）。
- 第一轮评审的两个 Minor（Immediate Readiness；PF 在 D3hot 时借出 VF）都在这个提交里修了。

### guest 的 FLR，修复前后

```mermaid
sequenceDiagram
    participant G as guest（持有者）
    participant H as EL2（pci_vdev.c）
    participant D as 设备
    G->>H: 写 DevCtl：Initiate FLR
    H->>D: 照写
    D->>D: MSI / MSI-X 关，表全屏蔽，消息清零
    Note over H: 修复前：影子与绑定照旧
    G->>H: 恢复：写回 MSI-X 向量 k 的消息，解除屏蔽
    H->>H: ptdev_msi_set 找到旧绑定（回 0）
    H->>D: 只清屏蔽，不写消息
    D-->>D: 向量 k 带着消息 0 上线，中断丢失
    Note over H: 修复后：resets() 先判出这是复位
    H->>H: shadow_reset + ptdev_msi_release_dev，ready_at = 现在 + 100 ms（有 Immediate Readiness 不设）
    Note over G,D: ready_at 之前 guest 的表访问读全 1，写被丢掉
    G->>H: 恢复：写回消息，解除屏蔽
    H->>H: 新绑定（回 1）
    H->>D: 写 hypervisor 的消息，再清屏蔽
```

## guest 能引起哪些复位

| 复位 | guest 能否引起 | 处理 |
|---|---|---|
| Initiate FLR（PCIe DevCtl） | 能，DevCap 有 FLR 时 | P3；之后 100 ms 不碰表（有 Immediate Readiness 不等）；PF 有 VF 借出时 FLR 位被丢掉 |
| AF FLR | 能，AF Capabilities 有 FLR 时 | 同上 |
| D3hot → D0，没有 No_Soft_Reset | 能 | P3；之后 10 ms 不碰表；PF 有 VF 借出时 PowerState 保持 D0（借出时 PF 一定在 D0）；没有借出时放行，VF 随之消失（代码里的 `shortcut:`） |
| D1–D3hot → D0，有 No_Soft_Reset | 不算复位 | 也是 10 ms 不碰表 |
| 总线复位（Bridge Control 的 Secondary Bus Reset） | 不能 | 桥的 Bridge Control 写被丢掉 |
| 关 VF Enable / 改 NumVFs 去掉借出的 VF | 不能 | 借出期间保留 VF Enable 和 MSE |

判断在 `resets()` 里，写之前读设备的能力位。

## 假总线与不变量

- 每个字节有只读、读写、写 1 清零三种位；BAR（PF 的 VF BAR 也是）只保留它的大小能解码的地址位。
- Initiate FLR、AF FLR、D3hot 到 D0 把功能复位到上电状态：BAR 为 0、解码关、MSI / MSI-X 关、MSI-X 表全屏蔽。
- PF 的 VF 随 VF Enable 和 NumVFs 出现，任一变小就消失，回来时是复位状态；VF Enable 置位时 NumVFs 只读。
- 功能只在 D0 发消息（Bus Master 开着，不论 Memory Space）。
- MSI-X 表就在 BAR 的内存里（按 BAR 地址映射，和 `pci_bar_read32` 读到的一样）。功能不应答内存时（不解码、不在 D0、复位或 D3hot 退出之后的窗口内），对表或 PBA 的任何访问都算失败，相当于 arm64 EL2 上的 SError。
- 总线 0：一个 host bridge；根端口 00:01.0 后面是 SR-IOV PF 01:00.0（64 位带屏蔽的 MSI、MSI-X、PM、PCIe FLR、AF FLR，3 个带 MSI 和 MSI-X 的 VF）；一个有 MSI、MSI-X 但没有功能复位的普通功能 00:02.0。
- IOMMU、Stage-2、MMIO 总线、MSI 与 INTx 绑定是假的，随机部分每 16 次调用拒绝 1 次。
- 每一步：一个 guest 经它被截获的 ECAM 窗口访问（1/2/4/8 字节、任意对齐、任意 BDF）或访问它的 MSI-X 页；或者对一个 VM 做创建、启动、复位、销毁、分配、收回、INTx。

每一步之后核对：
- hypervisor 的每次配置访问都是 1、2 或 4 字节，自然对齐，在 4 KB 之内；
- 功能的 BAR（PF 的 VF BAR）在放置的位置或复位留下的 0，解码时一定在放置的位置；
- 设备里的 MSI 地址 / 数据、MSI-X 表项，是 0 或 hypervisor 的；设备可能发出的，一定是它持有者的绑定；
- 借出的 VF 一直在：VF Enable、VF MSE、NumVFs、VF BAR 不变，PF 不复位；
- guest 读不属于它的功能得到全 1（它的 PF 上没借出的 VF 除外），它的访问写不到别的功能，也写不到别的功能的 MSI-X 表；
- 没人持有的功能：不解码、不 bus master、没有 MSI / MSI-X、没有 Stage-2 页、MSI-X 陷阱、MSI 或 INTx 绑定、IOMMU 归属；一个 VM 的 Stage-2 页和陷阱正是它持有的功能的；
- 不在自己 BDF 上被看到的功能，INTx 关着，除非它的线绑给了这个 VM。

参数：`PCI_FUZZ_SEED`（默认 1）、`PCI_FUZZ_STEPS`（默认 20000）、`PCI_FUZZ_TRACE`（打出每一步）、`PCI_FUZZ_DIRECTED=0`（只跑随机部分）。失败打印种子和步数，可以重放。默认运行进 `make host-test`。

## Linux 门禁里的复位

arm64 的 `make test-linux` 和 x86 的 `make test-x86-dm` 各加一步。VM2 绑着 igbvf，经 sysfs 复位它借到的 VF（`reset_method` 必须是 `flr`）。
- Linux 的恢复（`pci_restore_msi_state`）是唯一一次写回消息；igbvf 的 `reset_prepare` / `reset_done` 在前后把接口关了又开。
- 通过条件：复位之后 MSI-X 中断数变大，并且对 PF 至少 ping 通 1 次（PF 回应 VF 复位之后，链路可能超过 10 s 才起来）。

实现者给的数字（不是独立验收；日志在 `green/d3/linux-rev.log` 和 `green/d5/`）：
- 还原消息修复：失败。8 行 DMA blocked，中断 15 到 15，ping 0/5（arm64）。
- 带着修复：通过。arm64 中断 16 到 61，x86（SVM）38 到 89，ping 都是 5/5。

## 植入与变异

植入（RED，在三个缺陷的临时修复之上，20 个种子 × 至多 200000 步；`red/plants/result.txt`）：

| 植入 | 随机部分 | 首次失败的时间（中位 / 最长） |
|---|---|---|
| bar：BAR 写放到设备 | 20/20 | 34 / 142 ms |
| msiwidth：只影子 4 字节的 MSI 写，1、2 字节的到设备 | 20/20 | 17 / 32 ms |
| vfe：借出期间不保留 VF Enable | 20/20 | 46 / 166 ms |
| busmaster：静默不关 bus master（和 I/O） | 20/20 | 107 / 492 ms |
| mapped：收回时 BAR 留在 VM 的 Stage-2 | 20/20 | 16 / 30 ms |
| noquiet：收回时不静默 | 0/20 | — |

在最终代码上，前五种的随机部分仍是 20/20（`green/plants/result7a.txt`）。noquiet 的随机部分仍是 0/20，只有定向用例抓到（默认运行 5 行 FAIL）。

逐个还原修复（变异）。三列来源不同：
- 默认运行：我在 3191ccff（rebase 到 a1a1d746 之后）上用 `green/plants/build.sh` 重建，跑默认参数（定向用例 + 20000 步），记 FAIL 行数。
- 随机 20 种子：20 个种子 × 200000 步，只跑随机部分。f_noimm、f_lendpm 取自 `green/plants/result9.txt`，其余取自 `result7a.txt`、`result7b.txt`。result7 早于 cb4832d5 的定稿（按文件时间推断），不是在最终代码上跑的。
- 单元测试：我在 3191ccff 上重跑的 `pci_vdev_test`，只跑了默认运行为 0 的变异。

| 变异 | 默认运行 | 随机 20 种子 | 单元测试 |
|---|---|---|---|
| m_nodecode：不解码时不处理（P1） | 3 | 5/20 | |
| m_nobars：静默打开解码前不写回 BAR | 0 | 0/20 | FAIL |
| m_msiidx：MSI 仍绑下标 0（P2） | 3 | 20/20 | |
| m_msiclr：关 MSI 时清下标 0（P2） | 1 | 4/20 | |
| m_norst：不认复位（P3） | 20 | 2/20 | |
| m_noshadow：复位不清影子 | 5 | 0/20 | |
| m_norelease：复位不释放绑定 | 15 | 2/20 | |
| m_noflrcap：不查 DevCap 的 FLR 位 | 0 | 17/20 | PASS |
| m_noaf：不认 AF FLR | 8 | 6/20 | |
| m_afcap：不查 AF Capabilities 的 FLR 位 | 0 | 0/20 | FAIL |
| m_nopm：不认 D3hot 到 D0 | 4 | 0/20 | |
| m_nonsr：不看 No_Soft_Reset | 0 | 0/20 | FAIL |
| m_pmany：任何状态到 D0 都算复位 | 5 | 20/20 | |
| m_after：写之后才判断复位 | 10 | 0/20 | |
| m_unfiltered：用过滤前的值判断复位 | 8 | 10/20 | |
| f_nogate：表访问不看 `answers()`（P4） | 18 | 20/20 | |
| f_nopm：`answers()` 不看电源状态 | 6 | 20/20 | |
| f_notime：`answers()` 不看时间 | 12 | 6/20 | |
| f_noallones：`decodes()` 不认全 1 | 0 | 0/20 | FAIL |
| f_nod0：静默不把功能放回 D0 | 1 | 0/20 | |
| f_nowait：静默不等剩下的时间 | 6 | 1/20 | PASS |
| f_nosettle10：退出 D3hot 不等 10 ms | 15 | 20/20 | |
| f_nosettle100：FLR 后不等 100 ms | 6 | 6/20 | |
| f_noimm：不看 Immediate Readiness | 2 | 0/20 | |
| f_noleft：不应答又没有复位时不标 `unmasked_left` | 0 | 0/20 | FAIL |
| f_norefuse：不拒绝标了 `unmasked_left` 的功能 | 0 | 0/20 | FAIL |
| f_maskanyway：不应答也屏蔽 | 0 | 0/20 | FAIL |
| f_lendpm：PF 不在 D0 也借出 VF | 4 | 1/20 | |

28 个变异至少各有一种测试抓到。f_nowait 起初没有用例能稳定抓到：不等的话 `answers()` 为假，静默不碰表，改由复位屏蔽，仍然安全；但没有复位的功能会被标上 `unmasked_left`，不再分配给任何 VM。定向用例 `test_no_reset_left_low` 查的就是这种多余的拒绝。

## 运行次数

| 运行 | 规模 | 结果 |
|---|---|---|
| 默认运行 | 定向用例 + 种子 1 × 20000 步 | 3191ccff 上 PASS，5982344 次检查（我用 `green/plants/build.sh` 在本机重建；不是 `make host-test`） |
| `pci_vdev_test` | 192 条断言 | 3191ccff 上 PASS（同上，本机重建） |
| 植入脚本的基线 | 20 个种子 × 200000 步 | 0 失败（`result7a.txt`、`result9.txt` 的 none） |
| RED 长跑 | 100 个种子 × 200000 步 | 全部 PASS（`red/logs/long-fixed.txt`；在 RED 的临时修复上，不是最终修复） |
| 最终代码上复查 | m_noflrcap 20 个种子 × 200000 步 | 17/20（我在本机跑的） |

## 验证

- host-test、构建和提交检查：旧基线上逐个提交都通过（最后一个 2c4e0fa9 为 108 PASS，它与 3191ccff 的差别是后者多一个定向用例）。3191ccff 上 host-test 108 PASS。
- D 上门禁：和 [vITS 竞态测试](2026-12-27-vits-race-test.md)叠在一起跑，共用一次（树 a06f5e5d，基线 a1a1d746，QEMU 11.1.4）：全部 PASS，各项见那份 spec。VF 自复位后中断继续增长（SVM 41 → 87，VMX 36 → 80，ARM 14 → 60），ping 5/5。
- 更早在 2c4e0fa9 上（QEMU 9.2.4）跑过一整轮。D 上同时有别的负载时失败过两项（节流场景；VM1 内存恢复 25.6 s，上限 15 s），D 空闲后重跑都通过，develop 对照也通过。
- RK3588（2c4e0fa9，1 次上电，`rk3588-gates/pcifuzz/board/`）：常规回归 PASS；直通 RTL8125B 的 MSI 正常；补上了上一片漏跑的 5 次 VM2 创建 / 销毁，5/5。这块网卡没有内核可用的复位方法，guest 发起的复位在板上测不了。叠好的树又上板回归一次，PASS。
- 独立评审：第二轮复看 PASS。第一轮的 2 个 Minor（Immediate Readiness；PF 在 D3hot 时借出 VF）都在 cb4832d5 里修了，另有 2 个 nit。

## 顺带修的测试

2e7cd7e2 修的是上一片的 `optee_med_race_test`（[OP-TEE 中介层随机测试](2026-12-26-optee-med-fuzz.md)）。主机忙时它不稳，三处都是测试自己的错：
- `renew()` 普通地读假页的计数，另一个线程同时在发布新页：TSan 报竞争；
- 地址检查拿下标和第二次读的计数比，中间发出的一页看起来像交给 guest 的 host 地址；
- 线程多于空闲 CPU 时，只 pause 的等待者让 TSan 对 ticket 字的锁一直被读持有，持有者的解锁过不去：2 s 的运行要跑几分钟。

计数改成原子地读一次；等待者改成 yield（`tests/host/yield_spinlock.h`，只给这个测试用）。产品代码不变。

## 已知限制与缺口

1. **没有多线程版本**：两个 VM 的访问是单线程交错；`vdev_lock`、`ptdev_lock` 的锁序只靠读代码。
2. **`d3hot_delay` 为 0 的设备**：Linux 对某些设备（一些 Intel 设备）不等 D3hot 退出的 10 ms，hypervisor 仍按 10 ms 算，这段时间里的恢复写被丢掉（`settle()` 的 `shortcut:`）。等板上有这样的设备再按设备记延迟。
3. **手动 runtime suspend 的 PF**：PF 的 `power/control` 设成 `auto`、被挂起出 D0 后，借出它的 VF 会回 EBUSY。办法是 `echo on > power/control`。
4. **只有 host 测试覆盖**：MSI（不是 MSI-X）的恢复，和 Immediate Readiness。装着的设备都不表现这两种。
5. **真实设备上的 AF FLR**：只有假总线和定向用例走过；QEMU 场景和 RK3588 上没有带 AF FLR 的设备。
6. **`pci_vdev_bar_hit`**：MEM_REGION 用它拒绝改动直通 BAR 所在的范围；测试不发 hypercall，这条检查不在随机测试里。
7. **PF 看到的幽灵 VF**：PF 在没有 VF 借出时被 D3hot 到 D0 复位，VF 随之消失，hypervisor 没看到（`shortcut:`）；在 PF 的 VM 重新打开 VF 之前，这些 VF 读起来是不存在的。
8. **没有复位、又不应答的功能**：标上 `unmasked_left` 之后，到主机重启都不再分配（`ponytail:`）。

上一版的缺口“`decodes()` 遇到全 1”已在 cb4832d5 修掉：Command 读回全 1 算不解码。
