# 首次交出也复位；停机的 VM 归还设备不需要踢

- 状态：已实现，关卡② PASS（2026-12-28）。独立审查第一轮 FAIL（F1，见“结果”），改后第二轮 PASS；共用门禁与 RK3588 通过
- 提交：5470ca09（修复）、78311a37（测试），叠在 da86c677 上。F1 修正之前的版本是 548626f9、94d3f55c
- 基线：005b78e3，行号都是它的；路径省略 `hypervisor/`，`P/` = `common/pci/`
- 来源：[直通交接的三个小缺口](2026-12-28-passthrough-release-gaps.md) 已知缺口 2、[应答与换主](2026-12-28-spi-ack-owner.md) 已知缺口 5、[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md) 已知缺口 2
- 实验（一次性，不提交）：`rk3588-gates/firstreset/arch/`：`x.txt`（修复前后）、`mut.txt`（变异）、`regress.txt`（已有用例）、`sketch.diff`。RED、GREEN 的记录在 `rk3588-gates/firstreset/red/`、`green/`，审查 `review.md`

## 结论

1. **首次交出不复位：修。** 扫描给功能打一个标记，`pci_vdev_assign` 用已有的“欠复位”重试把它复位。没有新的等待代码。频率限制要跟着改一处（F1）。
2. **`HC_DEV_DEASSIGN` 不踢旧 vCPU：不改代码，这个缺口不存在。** 这个调用只接受 CREATED 的 VM，它的 vCPU 全是 OFF，没有人在等。原来的两处记录写错了，更正。

证据等级：**复现** = host 上用产品代码得到；**读**；**推断**。没有在 QEMU 或真机上观察到缺口 1 造成损坏。

| # | 缺口 | 位置 | 谁能触发，后果 | 证据 | 裁定 |
|---|---|---|---|---|---|
| 1 | 首次交出不复位 | `P/pci_vdev.c:918-934`：`owed` 为空就直接交出；复位只在 `:999` 的 `pci_vdev_quiesce` | 固件留下 DMA 环（如 PXE 后的网卡），驱动又先开 bus master 后复位（igb、igbvf、e1000e、nvme）：旧 DMA 写进**首个 VM 自己**的 RAM。不跨 VM，guest 不能主动触发 | 旧环仍在跑：复现，静态和运行期、PCIe FLR、AF FLR、PF 都是；真实固件留下环：推断 | **修** |
| 1a | 同上，设备没有 FLR 也没有 AF FLR | 同上 | 同上 | 复现 | 接受，同 ADR-0043 已接受的风险 |
| 2 | DEASSIGN 之后不踢 | `common/hypercall/hypercall.c:721` 先要求 CREATED | 无 | 释放后别的 VM 立刻绑定成功：复现；对照（vCPU 为 RUNNING）得到 EBUSY | **不改** |

## 1. 首次交出

### 各平台

| 平台 | 固件会留下什么 | 改动的效果 |
|---|---|---|
| RK3588，RTL8125 | 什么也没有：每次启动 `pcie_link.c:155-158` 把 PERST# 拉低 100 ms 再建链（读） | 不复位，多打一行：RTL8125 两种复位都没有（以前上板只读确认）。等待 0 |
| arm64 QEMU | 没有固件碰设备 | 只是回归；igb 每次启动多约 100 ms |
| x86 QEMU（SVM、VMX） | 门禁的 igb、e1000e 带 `romfile=`，没有 PXE | 同上 |
| x86 真机 | 唯一可能受害的，手上没有 | 修的就是它 |

三个架构的四条分配路径都经过 `pci_vdev_assign`：`arch/arm64/guest/pt_pci.c:220`（静态与运行期）、`arch/x86/common/vm_x86.c:238`（运行期）、`:371`（静态）。

### 对照

- **VFIO**（KVM 的直通）：每次打开都先 `pci_clear_master`，再 `pci_try_reset_function`（`vfio_pci_core.c:517、524`），失败只记下来，照样交出。
- **ACRN**：hypervisor 不复位（`vpci.c:816-823` 只检查能力）；DM 在分配前写 sysfs 的 `reset`（`passthrough.c:430-447`），首次也做。pre-launched VM 没有这一步（读）。
- **Xvisor**：直通代码里没有找到 PCI 功能复位（搜索，未通读）。

### 设计

```mermaid
sequenceDiagram
    participant S as pci_scan
    participant A as pci_vdev_assign
    participant F as 功能
    participant V as 首个 VM
    S->>F: 关 bus master、MSI / MSI-X，置 INTx Disable（已有）
    S->>S: 记录里 fw = true（新）
    Note over A: iommu_assign 已把它接进 VM 的域，bus master 仍关
    A->>A: owed_from：fw 为真，算欠复位（新）
    A->>F: reset_fn → flr：FLR，等 100 ms，写回扫描值（已有）
    alt 应答，或没有复位能力
        A->>A: fw = false，继续映射 BAR
        V->>F: 驱动打开 bus master：旧环已不在
    else 约 1 s 不应答
        A-->>V: 拒绝；fw 保持，下次 assign 再试
    end
```

1. `include/pci.h`：`struct pci_pdev` 加 `bool fw`，“固件留下的样子：交给首个 VM 之前要复位”。`owed` 旁的注释和 `pci_vdev_assign` 的约定同步。
2. `P/pci.c:198` `record()`：初值 `.fw = true`。VF 的记录（`:617`）不打：VF Enable 刚建出它，VF 的 BAR 也没有映射给 PF 的 VM。
3. `P/pci_vdev.c`：`owed_from` 先看 `fw`，静态 VM **不**例外；`reset_fn` 只在复位成功（含“没有复位能力”）后清 `fw`；拒绝那行日志改成 `not reset: refused`，因为它不一定有上一个 VM。`flr()` 上方的 `ponytail:` 注释补一句：每个功能首次交出时也等一次，静态的在启动时。
4. `P/pci_vdev.c` `reset_fn`（审查 F1 之后加）：只有受频率限制的复位（`limit`）才记 `reset_end`、`reset_cost`。assign 里的复位由开机或 Service VM 发起，不是 guest 重启能反复触发的，所以不计。

复位开始时：bus master 为 0，INTx Disable 为 1，IO / MEM 解码可能还开着（扫描只关前者，解码保留固件的值）。解码不影响 DMA，FLR 之后也关了。

**模式**：沿用已有的“欠复位”状态，不新增抽象。`owed` 存的是 VM 指针，固件不是 VM，所以用单独的一位，不造假指针。

**保留扫描所得**：Device Control (2)、BAR、Cache Line Size、Interrupt Line、PF 的 ARI 和 VF BAR，`flr` 与 `pci_sriov_restore` 已经写回。桥、host bridge、IOMMU 永远不分配，所以不会被复位；没有分给 VM 的功能也不碰。

### 代价

| 情形 | 等待 | 在哪里 |
|---|---|---|
| 没有复位能力 | 0，一行日志 | — |
| 正常 | 约 100 ms，每个功能每次开机一次 | 静态：启动时，还没有 VM 在跑；运行期：Service VM 的 `HC_DEV_ASSIGN` |
| 不应答 | 约 1.1 s（host 假时钟 1104 ms）；加上在途事务，上限 1.8 s | 同上；此后每次 assign 再试 |

- 上限与 `reset_fn` 在 assign 里的重试相同，那条路径已被接受：关中断、持目标 VM 的生命周期锁，同 pCPU 的 VM 停这么久。DM 等暂停的上限是 2 s。
- ~~**副作用一**：首次交出后约 0.9 s 内 VM 就重启或归还，频率限制会跳过那次复位，记为欠着；换主时仍会复位。`ptreset` 场景第 2 次启动只有约 0.5 s，复位可能因此从销毁挪到下一次 assign（推断），期望输出不变。~~
  **更正**：这是一个真的回归，而且范围写窄了，见“结果”的 F1；已修，首次交出不再影响之后的复位。`ptreset` 的时间也写错了：500 ms 是创建第 2 次启动**之前**的等待，第 2、3 次启动各有 1500 ms（`tests/svm/cases/ptreset.c` 的 `service()`）。
- 限制的上限因此变成：循环重启仍至多占十分之一，另加每次 assign 一次复位。
- **副作用**：静态 VM 的设备若复位后不应答，这个 VM 起不来，与设备缺失时相同；以前要到首次重启才发现。

### 放弃的方案

| 方案 | 理由 |
|---|---|
| 扫描时统一 FLR，只等一次 100 ms | 会复位没人要的功能（显卡、带管理口的网卡），还要一套并行等待的新代码 |
| 首次 assign 前调用 `pci_vdev_quiesce` | 它要一个有主人的 `pci_vdev`；关 bus master、MSI、INTx 扫描时已做过 |
| `owed` 指向一个假 VM | 每个读 `owed` 的地方都要认识它 |
| 静态 VM 例外，或失败时照样交出（同 VFIO） | 静态 VM 正是启动时接手固件设备的那个；不应答的设备交出去也不能用 |
| 只记录，等真机出现再修 | 改动只有几行，复用已测过的路径；到时排查内存被改写要贵得多 |

## 2. DEASSIGN 与旧 vCPU

- `dev_call`（`hypercall.c:720-723`）持生命周期锁，只放行 CREATED。进入 CREATED 只有两处：`vm_lifecycle.c:137`、`:294`，之前都调用 `vcpus_off`，把每个 vCPU 置 OFF、`leaving` 清 0；离开它的 `vm_start` 要拿同一把锁。
- 因此 `drained()`（`common/irq/ptdev.c:48`）立刻放行，等待时间是 **0**。踢一下也没有对象：`vgic_pt_settle` 跳过 OFF 的 vCPU。
- 会碰到在跑的 vCPU 的是 `HC_PTDEV_RELEASE`，它已经踢了（`hypercall.c:680`）。x86 的 `vm_arch_ptdev_unbind` 返回 false，从来不等。
- 剩下的一条缝：归还后旧 VM 又启动，它的 vCPU 正在装载、还没走到 `pt_check` 时，别的 VM 来绑同一条线，得到 EBUSY，而 `HC_PTDEV_PCI` 把它报成 EINVAL。窗口是一次装载（推断，微秒级）；线不会给错人，重试即可。接受。
- **重做条件**：允许从 STARTED 的 VM 归还设备，或实际见到 INTx 绑定的 EINVAL。届时在 `dev_call` 放锁后调 `ptdev_settle`，并把 EBUSY 原样报出来。

## 范围

- 改：`include/pci.h`、`P/pci.c`、`P/pci_vdev.c`；`tests/host/pt_pci_test.c`、`x86_pci_test.c`。
- 文档，合入时做：ADR-0043 一条修订（“首次交出不做 FLR”改掉）；`current-architecture.md` 复位那条补一句；上面三份来源 spec 的缺口指向本文，`spi-handover-gaps` 第 34、107、216 行写明更正。`msixraw` 的草稿也改 ADR-0043 同一段，在它之后写。
- 不做：PM 复位、总线复位、平台设备（`pt_mmio.c`，没有已知的复位）、ABI、vGIC、`ptdev.c`；vPSCI、`vm_lifecycle`、Stage-2、调度器测试归 `lifemodel`。

## 验收条件

放 `pt_pci_test.c`，用 `flr_board()` 的假设备（它自己会调 `pt_pci_init`）；`armed` = 固件留下的环，在它返回之后、assign 之前置位。

| # | 布置与断言 | 修复前 | 怎样会假通过 |
|---|---|---|---|
| A1 | {静态 VM1，运行期 VM2} × {00:03.0 PCIe FLR，00:04.0 AF FLR，00:06.0 PF}：assign 成功；复位恰好 1 次；`armed` 为假；发 FLR 时 ~~Command 低 3 位为 0~~ bus master 为 0、INTx Disable 为 1（**更正**：解码可能还开着）；100 ms 内没有访问 | FAIL，6 / 6 | 先前的用例已把记录的 `fw` 清掉：每次都要重建板子并重扫；先断言 assign 之前复位数为 0 |
| A2 | 接 A1：Command = 0x400；DevCtl 0x2830、DevCtl2 0x0010；BAR（含 64 位、I/O）、Cache Line Size、Interrupt Line 与扫描时相同；PF 的 ARI 与 VF BAR 相同 | PASS（没有复位） | 没有同时断言复位发生过 |
| A3 | 00:05.0（无复位能力）：assign 成功，复位 0 次，`armed` 仍为真（接受的缺口） | PASS | — |
| A4 | 00:03.0 永不应答：静态 VM1 的 assign 失败，2 s 内返回；**立刻**由 VM2 再试也失败；恢复应答后**立刻**再试，成功且 `armed` 为假。IOMMU 每次都放回 | FAIL | 恢复后先把时钟拨过频率限制，就看不到 M5 |
| A5 | 只在首次：A1 之后 deassign（过了频率限制）复位一次，再 assign 复位 0 次 | 后半 PASS | 没拨时钟，deassign 被跳过，复位挪到 assign |
| A6 | `pt_pci_init` 之后所有功能复位 0 次；VF 首次借出复位 0 次 | PASS | 没断言 VF 真的借出 |
| A7 | `x86_pci_test`：`pci_scan(false)` 之后 PF 和普通功能的 `fw` 为真 | FAIL（无此字段） | — |
| A8（F1 之后加） | {静态 VM1 重启，VM2 原地复位} × 首次复位后 {立刻应答，晚 900 ms 应答}，assign 后 300 ms 到 5 s 重启：VM 自己留下的环被复位掉。随后限制仍有效：约 7 个复位耗时后再重启不复位，约 10 个后复位 | 548626f9 上 FAIL；基线上到不了这一步（首次没有复位） | 重启前先把时钟拨 20 s，正好盖住出问题的窗口（F2：原来的用例全是这样） |

**已有用例要跟着改**：草图下 `pt_pci_test.c` 有 7 条断言失败（1304 出现 4 次，1439、1445、1938），都是因为多了首次那一次复位：改成以 assign 之后的次数为基数，并在第一次静默前拨过频率限制（F1 修正之后不用拨，已去掉）。不得放宽断言本身。其他相关的 8 个二进制在草图下全部通过。

缺口 2 不加用例：`hypercall_test.c:1887` 已守住“只接受 CREATED”，`ptdev_test` 已守住 `drained`。

**变异**（架构师已在草图上全部跑过，都能区分；M6 用的是已有的 VF 借出用例）：

| 变异 | 由谁抓到 |
|---|---|
| M1 扫描不打标记 | A1、A7 |
| M2 成功后不清 | A1（assign 被拒） |
| M3 没成功也清 | A4 |
| M4 静态 VM 例外 | A1 静态行、A4 |
| M5 首次也受频率限制 | A4 的“立刻再试” |
| M6 VF 的记录也打标记 | A6 |

## 必需门禁

- `make host-test`；`make test`（含 `test-qemu-ptreset`、`test-qemu-smmu`）；`make test-linux` 两遍；`test-x86`、`test-x86-linux`、`test-x86-dm`，SVM 与 VMX 各一次。都在 D 上，可与其他切片叠跑。日志里不得出现 `not reset: refused` 或 `not answering after its reset`。
- **RK3588**，`linux_smmu` 镜像，一次上电。要看到：
  1. 启动时 `PCI 41:0.0 has no function reset: quiesced only` 出现在 `41:0.0 10ec:8125 -> VM1` **之前**（基线启动时没有这一行，只在重启后有）；
  2. 两个 VM 都到 shell，VM1 的 r8169 打开 MSI-X，发 200 个包，中断计数跟着涨；
  3. VM1 重启一次后同样可用。
  这只是回归：板上没有能复位的功能，不证明 FLR 路径。

## 计划

时间盒：半天，到期没做完的记为已知缺口。

1. **RED**：写 A1–A7，在基线上跑；A1、A4、A7 失败，其余通过。A7 要用新字段，先只加字段、不置位来编译。
2. **GREEN**：一个修复提交 `[kernel][fix] pci: reset a function before its first VM`；它必须单独通过 host-test，所以已有用例的 7 处基数随它改。新用例一个测试提交。跑 M1–M6，再编译 arm64（含 rk3588）、SVM、VMX，0 警告。
3. 独立审查与门禁并行，然后上板。

## 结果

**审查 F1（major），已修**：频率限制原来把首次交出的复位也算作“上次复位”。

- 后果：VM 在这次复位耗时的**九倍**之内重启，就带着自己刚设的环继续。平常约 0.9 s；复位后晚 900 ms 才应答的设备约 9 s，最坏约 16 s。记下的“欠复位”没有人还：静态 VM 按例外原样拿回，`HC_VM_RESET` 根本没有下一次 assign。旧环写的是同一个 VM 重装后的 RAM，不跨 VM。
- 性质：回归。基线上首次静默总会复位（`reset_cost` 为 0）。本文原来把它写成可接受的副作用，是设计的错。
- 为什么没测到（F2）：每个用例在静默前都把时钟拨了 20 s。
- 修法：设计第 4 步。A8 在 548626f9 上失败（16 条断言，两条路径都有），修正后通过。

F3 是文字：`ptreset` 的时间、LTR 缺口已在上文更正；另外两处在代码里，随修复提交改了：不应答的那行日志去掉“given to no other VM”（首次时谁也不给）；`pci.h` 写明扫描值由 `pci_vdev_quiesce` 和 `pci_vdev_assign` 的复位写回。

| 项 | 结果 |
|---|---|
| RED，基线（`red/base.txt`，每个 10 遍，输出相同） | A1（6 种组合）、A4、A7 按写明的原因失败；`pt_pci_root_test`、`pci_cfg_fuzz_test` 通过 |
| F1 修正后（`red/early-reboot.txt`，10 遍，输出相同） | `pt_pci` 2212 条断言通过；`x86_pci` 176 条、`pt_pci_root`、`pci_cfg_fuzz` 通过 |
| 变异（`red/mutants.txt`、`mutants-extra.txt`） | 28 个，杀掉 27 个，其中包括“首次复位也计入限制”（即 548626f9）和“去掉频率限制”。活下来的 N8（映射 BAR 之后才复位）效果等价：VM 没有在跑，拒绝时映射会撤销。裁定不加测试 |
| 每个提交单独（5470ca09、78311a37，`green/builds-2.sum`） | qemu_virt、RK3588（各含 SMMU 配置）、x86 SVM / VMX 构建 0 警告，arch 边界检查和 `make host-test` 通过 |
| 单片门禁（D，94d3f55c，F1 修正前，`green/sum`） | `make test` 1069 s（含 `ptreset`）、`test-x86` 与 `test-x86-dm` 各 SVM、VMX 通过。SVM 的 `test-x86-dm` 有一次启动偏慢（`/init` 在 9.3 s，其余 1.7–3.4 s），重跑一遍也通过；审查判断不是本改动，那时 D 很慢，慢是不是邻槽造成的只是推断。F1 修正后（78311a37）重跑：`make test` 842 s、SVM `test-x86-dm` 462 s 通过 |
| 独立审查（`review.md`） | 第一轮（94d3f55c）FAIL：1 major（F1），2 minor（F2、F3）。第二轮（78311a37）PASS：三条都关闭，没有新发现。接受：离上次静默复位不到九倍耗时的第二次重启，仍给 VM 留下它自己的环，与基线相同 |
| 共用门禁（`stack11/gate/`，D） | 在 74b5b34c 上跑：本切片两个提交之上叠了另一个切片的 5 个提交，PCI 文件与 78311a37 相同。`make test` 925 s（`ptreset` 的 `kept=0`）；`test-x86` SVM 120 s、VMX 111 s；`test-x86-linux` 314 s、157 s；`test-x86-dm` 477 s、226 s；`test-linux` 3 遍（417、426、421 s）；`test-soak` 1821 s；`test-hsm-fuzz` 114 s；OP-TEE 92 s，都通过 |
| 共用门禁（本机） | 5470ca09、78311a37、74b5b34c 各自构建 0 警告、`make host-test` 0 失败。变异重跑 27 个（N17 没有重跑，RED 时已杀掉），只有 N8 活下来 |
| RK3588（`stack11/board/`，74b5b34c，`linux_smmu`，上电一次） | 只是回归：RTL8125 没有 FLR，**板上没有走到复位路径**。41:0.0 首次交给 VM1 之前打印 `has no function reset: quiesced only`（符合设计，基线没有这行）。首次启动后 200 个包、200 次 MSI-X 中断；VM1 重启后网卡恢复，3 个包、3 次中断；再解绑、重绑驱动后 200 个包、203 次中断。没有“拒绝”或“不应答”的日志 |

只有 host 证据的：固件的环被清掉、F1 的修正。没有观察到真实固件留下环。

**关卡② 裁定：PASS。** A1–A8 通过，去掉修复的变异都被抓住；审查无未决项；三个架构的 QEMU 门禁与板上回归通过。FLR 路径没有真机证据，不挡合入：同一个 `flr()` 早已用于重启时的复位，这里只是更早调用；重做条件是某块板直通带 FLR 的设备，那时在板上补测首次交出。

## 已知缺口

1. 没有 FLR / AF FLR 的设备，首次交出仍带着旧环。重做条件同 ADR-0043：加 PM 复位。
2. Linux 标为 `quirk_no_flr` 的设备（`drivers/pci/quirks.c:5562-5572`，如 AMD 0x1487、Intel 0x1502）宣称有 FLR 但不好用；以前首次重启才碰到，现在启动就碰到。重做条件：某块板直通这样的设备，加例外表。
3. Resizable BAR 的大小在复位后不恢复：固件调大过的 BAR，以前首次重启后才出问题，现在从第一个 VM 起。重做条件：某块板有这样的设备（`flr()` 的注释已写明）。
4. 固件若把设备留在 D3hot，这里不先唤醒就发 FLR；按规范复位后回到 D0（推断，没有查原文）。
5. LTR 的最大延迟（扩展能力里的两个值）复位后不写回，只写回 Device Control 2 里的 LTR Enable（审查，读）。固件配过的设备会带着 0 运行，影响的是省电与延迟，不是隔离（推断）。以前首次重启后才这样，现在从首个 VM 起。重做条件：某块板上的设备因此变慢或出错。
6. 首次 FLR 成功时不打印，QEMU 日志看不出它发生过：证据只有 host 测试（审查）。
