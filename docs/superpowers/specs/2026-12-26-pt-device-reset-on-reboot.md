# 直通设备停用与换主时的复位

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

VM 重启时，hypervisor 对直通的 PCI function 只做静默处理（`pci_vdev_quiesce`）：关 IO / MEM / 总线主控、置 INTx Disable、关 MSI / MSI-X。
没有 FLR，设备内部仍保留旧 Guest 设置的 DMA 环和状态。来源：[DM PCI 侧随机测试](2026-12-26-dm-pci-input-fuzz.md)已知缺口 6。

### 核实结果

- **会跨 VM**：运行期分配的 function 与借出的 VF，归还后可以再分给任何 VM。新 VM 的驱动打开总线主控、但还没复位设备的这段时间里，
  设备按上一个 VM 留下的环地址写新 VM 的内存，也会把新 VM 的内存读出去发送。igb、igbvf、e1000e、nvme 的 Linux 驱动都有这个窗口。
  ADR-0043 写的“影响只在本 VM 内”不成立，本片修订。
- **VM 重启**：只伤自己。静态表里的 function 不会换主。
- **RK3588 的 r8169**：驱动先复位再开总线主控，没有这个窗口；网卡是否支持 FLR 待上板只读确认。
- `vm_x86.c` 里“有 FLR 的设备直通时再做”的条件已经满足（门禁用的 igb / igbvf 都支持）。

## 决定

- 只改公共的 `pci_vdev_quiesce`：重启、销毁、归还、借出的 VF 归还四个时机，两种架构，都经过它。
- **能力**：PCIe FLR（DevCap bit 28）优先，其次 AF FLR；都没有则只静默并打印一行，写进已知缺口（2026-12-26 补：这样的 function 照常可分配，同 Linux vfio，作为接受的风险写进 ADR-0043）。不做总线复位与 PM 复位。
- **顺序**：关总线主控 → 等在途事务完成 → 发 FLR → 至少 100 ms 不碰配置空间 → 读 Command 直到不是全 1，约 1 s 后放弃 → 恢复。
- **恢复**：Command 只留 INTx Disable；DevCtl / DevCtl2 恢复成~~交给这个 VM 时~~扫描时记下的值（2026-12-26 补：`pci_scan_caps` 记录，即固件留下的值；VF 在借出时扫描）。~~BAR 沿用“打开 Memory Space 时写回”~~（同日补：复位后立即写回，见“复位的实现”）。
- **放弃时**：设备保持静默，打印一行；不得再交给别的 VM。
- **SR-IOV**：有 VF 借出时不复位 PF；借出的 VF 在归还和关 VF Enable 之前复位。
- 全部复位完成后才解除 IOMMU 映射。
- **等待方式**：同步忙等，每个 function 通常约 100 ms，最坏约 1.8 s，期间该 pCPU 上的其他 VM 也停住。用 `ponytail:` 注释写明；
  有实时 VM 共用这个 pCPU，或一个 VM 有多个这样的 function 时，改成延后等待。

约束：真机上先只读确认能力位；不对配置空间做随机写；本片至多两次上电。

## 验证

host 测试；QEMU 上用 igb 演示跨 VM 的写入（修复前能看到，修复后没有）；`make test` 与 x86 的直通场景；SR-IOV 环境；RK3588 直通网卡在 VM1 重启后仍可用。

## 泄漏：哪些路径会跨 VM

依据 RED 对本仓库与 Linux 6.12.103、QEMU 11.1.4 的阅读（`rk3588-gates/ptflr/red/scope.md`）。静默之后设备仍留着 RX/TX 环的基址与指针、RCTL.EN / TCTL.EN、NVMe 的 CC.EN 与队列、FIFO 里的包和未完成的命令；BME=0 只是暂时发不出请求。

| 时机 | IOMMU 那时映射的 | 跨 VM |
|---|---|---|
| DM 拉起的 VM 重启（`vm_reset`） | 域保留，仍是这个 VM 的 RAM | 否 |
| 静态 VM 重启（`vm_restart`） | 擦除期间阻断，重建后挂回同一块 RAM | 否 |
| 销毁、deassign | 阻断（STE abort、VT-d P=0、AMD-Vi DTE 释放） | 本身不，但 function 空出来了 |
| 再分配给任何 VM | 新 VM 的 RAM：旧环里的 IOVA 落在新 VM 的 GPA 上 | **是** |
| 借出的 VF 还回后再借出 | 同上；VF 只被静默，PF 驱动收不到 VFLR | **是** |

- 静态表里的 function 运行期分配会被拒，永远只属于那个 VM。
- 运行期分配的 function 在 deassign 或销毁后没有登记 owner，任何 VM 都能 assign。恶意的上一任可以把环指到新 VM 内核会落脚的 GPA，再从外部灌包。这是隔离漏洞。
- 重启只伤自己；干净的 `reboot` 会走驱动的 shutdown，出问题的是崩溃、sysrq b、看门狗这类不关设备的重启。

### 驱动的窗口

BME 由 Guest 透传写进硬件，hypervisor 从不置位；Linux 的 PCI 核心与 `pcim_enable_device` 也不置，只有驱动会。

| 驱动（Linux 6.12） | 打开 BME | 自己复位硬件 | 窗口 |
|---|---|---|---|
| r8169（RK3588 的 RTL8125） | 只在 open 时 | probe 时 `rtl_hw_reset` | 无：先复位后开 BME |
| igb | probe 中 | 之后 `reset_hw` | 有 |
| igbvf | probe 中 | 之后 `reset_hw` | 有 |
| e1000e | probe 中 | 之后 `reset_hw` | 有 |
| nvme | `nvme_pci_enable` | 之后 `nvme_disable_ctrl` | 有（驱动注释自己说设备可能完成管理队列上“不知道指向哪块内存”的命令） |

QEMU 的 igb 在 BME 从 0 变 1 的那次写里冲出排队的包，和真机一样。

## 复位的实现

```mermaid
sequenceDiagram
    participant C as 调用方（vm_reset / destroy / deassign / VF 归还）
    participant Q as pci_vdev_quiesce
    participant F as function
    participant I as IOMMU
    C->>Q: 静默
    Q->>F: 屏蔽 MSI-X 向量，关 IO / MEM / BME，置 INTx Disable，关 MSI / MSI-X
    Q->>Q: 有 VF 借出的 PF，或离上次复位不到其耗时的九倍？是则记为欠复位，跳过
    Q->>F: 轮询 TRPND（AF：TP），等 100 / 200 / 400 ms，仍未清也继续
    Q->>F: DevCtl.Initiate FLR（或 AF Ctrl FLR）
    Q->>Q: 忙等 100 ms，不碰配置空间
    loop 至多约 1 s
        Q->>F: 读 Command，直到不是全 1
    end
    alt 应答了
        Q->>F: 写回扫描时的 DevCtl（与 DevCtl2），Command = INTx Disable
        Q->>F: 非 VF：写回 BAR、Cache Line Size、Interrupt Line（解码仍关）
        Q->>F: PF：写回 ARI Capable Hierarchy 与 VF BAR
    else 没应答
        Q->>Q: 打印一行，记为欠复位
    end
    C->>I: iommu_release / 还 VF
```

- **位置**：`pci_vdev_quiesce` 末尾的 `reset_fn`。arm64 的 `quiet()`、x86 的 `quiet()` 都调它，所以重启、销毁、deassign、借出的 VF 归还四个时机都覆盖；`iommu_release` 在它之后。
- **能力**：扫描（`pci_scan_caps`）记下 PCIe 能力的位置和 DevCtl / DevCtl2。DevCap bit 28 有 FLR 就用 PCIe FLR；否则 AF 能力要同时有 TP 和 FLR 位；两者都没有，打印 `has no function reset: quiesced only`，视为完成。
- **等在途事务**：BME 已关之后照 Linux 的节奏，至多 700 ms，等不到也照样发 FLR。
- **等应答**：100 ms 后读 Command（VF 的 Vendor ID 本来就读全 1，所以不用它），直到不是全 1，约 1 s 放弃。Linux 等 60 s，在关中断的上下文里不可接受。
- **恢复**：DevCtl 写回扫描时（VF 为借出时）的值（去掉 FLR 位）；PCIe 能力版本 ≥ 2 时写回 DevCtl2；Command 只留 INTx Disable。
  ~~BAR 不另做：非 VF 的 function 在下一个 Guest 打开 Memory Space 时由已有逻辑写回（hv027）~~。2026-12-26 补：非 VF 的 function 复位后立即写回 BAR（含 64 位高半与 I/O BAR）、Cache Line Size 和 Interrupt Line，Memory Space 仍关（同 vfio 的恢复）。
  原因：Guest 在打开解码之前就读 BAR（Linux 枚举就是这样），否则读到的是“未分配”；Cache Line Size 与 Interrupt Line 的 Guest 写被丢弃，只能由 hypervisor 写回扫描时的值。
  VF 的 BAR 读自它的记录，Interrupt Line 只读，所以 VF 不写。MSI / MSI-X 由 Guest 重新编程。
- **ARI**：FLR 清掉 PF 的 ARI Capable Hierarchy，VF 的偏移会因此变化；复位成功后写回扫描时的值（Linux 的 SR-IOV 恢复也这样做）。VF BAR（64 位的两半）同样写回。
  System Page Size 复位后就是唯一接受的 4 KB，NumVFs 由下一个 Guest 自己写，都不恢复。
- x86 `vm_x86.c` 里“等有 FLR 的设备再发”的 `shortcut:` 注释删除。
- **两种复位都没有**：只静默，打印 `has no function reset: quiesced only`，照常可分配（决定，同 Linux vfio）。`pci_vdev.c` 的 `ponytail:` 注释与 ADR-0043 写明了这个接受的风险和升级路径。

### 频率限制

- 静默时，若这个 function 上次复位结束到现在不到上次复位耗时的九倍，就不复位，记为欠复位；它的 VM 照常带着它继续。
- 原因：Guest 可以不停地重启，每次都让 hypervisor 关中断忙等至少 100 ms。限制后循环重启在这件事上至多占这个 pCPU 约十分之一（每个 function）。
- **2026-12-28 补**：“上次复位”只算受这个限制的复位，即静默时的；assign 里的不算。同一天起首个 VM 的 assign 也复位，若它也算，刚启动就重启的 VM 会带着旧环继续，见[首次交出也复位](2026-12-28-first-handover-reset.md)。
- 时钟比上次结束时间小（回绕）时照常复位；不是 `pci_scan` 建的记录（host 测试）不受限。
- assign 前的重试不受限：function 要换主时一定复位。所以重启后紧接着销毁或 deassign 的 function 是欠着的，下一个 VM 的 assign 会复位它；离开它的若是静态 VM、又由它自己拿回，则按下面的例外不复位。

### “欠复位”规则

- **何时记下**：`pci_pdev.owed` 记成离开它的那个 VM，情形有三：
  - 它是 PF，且有 VF 正借给别的 VM：复位会把 VF 拿走，所以不复位；
  - FLR 之后约 1 s 仍不应答：打印 `not answering after its reset: given to no other VM`（2026-12-28 起只到 `reset`）；
  - 被频率限制跳过（见上）。
- **拒绝什么**：`pci_vdev_assign` 先再试一次复位，不受频率限制（设备可能已经应答，或 VF 已还回）；仍欠着就打印 `not reset since its last VM: refused`（2026-12-28 起是 `not reset: refused`），返回 -1。
  DM 拉起的 VM 也不例外，包括离开它的那个 VM 自己再拿。
- **何时清除**：任何一次复位成功（静默时或 assign 前的重试）。
- **静态 VM 例外**：离开它的若是静态 VM，这个 VM 拿回自己的 function 时不重试、不拒绝，按原样接回。静态 function 只属于它，拒绝就等于让它重建失败；它自己的旧 DMA 只伤自己。这个例外不区分静态表里的与运行期分配的 function，见已知缺口 6。

### 等待的代价

| 情形 | 这个 function 的忙等 |
|---|---|
| 两种复位都没有 | 0（只打印一行） |
| 有 VF 借出的 PF | 0（记为欠复位） |
| 正常 FLR | 约 100 ms，加几次配置读 |
| 有在途事务 | 再加至多 700 ms |
| 复位后迟迟才应答 | 再加至多约 1 s |
| 始终不应答 | 约 1.8 s，之后记为欠复位 |
| 被频率限制跳过 | 0（记为欠复位） |
| assign 前重试 | 同上各项，发生在 assign 的上下文里 |

- 一个 VM 的多个 function 依次等待，时间相加。
- 循环重启的代价：频率限制让每个 function 至多占 pCPU 约十分之一。
- 等待在关中断、持 VM 生命周期锁的情况下忙等：DM 拉起的 VM 在 Service VM 的 hypercall（HC_VM_RESET、HC_VM_DESTROY、deassign）里；静态 VM 的重启在它 vCPU0 所在 pCPU 的调度循环里。
- **谁跟着停**：共用这个 pCPU 的所有 VM；这段时间也不响应暂停（DM 等暂停最多 2 s）；`vm_restart` 每次 2 ms 的擦除额度管不到它。
- `ponytail:` 注释写明了这个上限。改成“发出 FLR 立即返回，余下的等待挪到 `vm_start` 或下一次 assign”（同 `scrub_step`）的条件：实时 VM 与 Service VM 或重启中的 VM 共用 pCPU，或一个 VM 有约两个以上这样的 function。

## 测试

- **假 ECAM**（`tests/host/pt_pci_test.c`）：每个 function 可有 PCIe 或 AF 能力；FLR 清掉 `armed`（代表上一任的 DMA 环）、Command、BAR、MSI-X Enable、DevCtl / DevCtl2、VF Enable；复位后 100 ms 加 `extra` 内读全 1、写丢弃；`trpnd` 控制 TRPND / TP 读到几次置位；时钟 1 MHz，每读一次前进 1 ms。
- **总线**：00:03.0 有 FLR 的网卡，00:04.0 只有 AF FLR，00:05.0 什么复位都没有的 edu，00:06.0 有 FLR 的 PF 和两个 VF。
- **用例**：
  - 重启、deassign、借出的 VF 经 deassign 或借用方销毁归还：复位一次，此时 BME 已关、无在途事务；100 ms 内不碰设备；之后 Command 0x400，DevCtl / DevCtl2 恢复；都在 `iommu_release` 之前；下一个 Guest 打开 Memory Space 后 BAR 回来、MSI-X 关着。
  - 设备晚 150 ms 应答：等它；始终不应答：2 s 内放弃。
  - AF FLR 先等 TP 清掉。
  - edu 只静默；PF 有 VF 借出时不复位；没有 VF 借出时关 VF 并复位 PF。
  - deassign 时放弃的 function 不给任何 VM，包括离开它的 DM 拉起的 VM，直到 assign 时重试成功；静态 VM 原样拿回自己的。
  - 复位后立即读回 BAR（64 位、I/O）、Interrupt Line、Cache Line Size，解码仍关；PF 的 ARI Capable Hierarchy 与扫描时一致。
  - 两种复位都没有的 function 只静默，照常交给另一个 VM。
  - 循环重启：至多每十个复位耗时复位一次；复位后紧接着销毁或 deassign，function 欠着，别的 VM 的 assign 会复位它。
  - 假件的 TRPND 按时间清除（不再按读次数）。
  - 已有用例照常通过：带 AF 复位的 PF 现在在 deassign 时被复位。
- **结果**（`rk3588-gates/ptflr/`）：
  - RED：`pt_pci` 406 条断言，10 条失败；其余 94 个二进制通过（`red/host-test-red.log`）。
  - 修复提交 `pt_pci PASS (373 assertions)`，测试提交 `pt_pci PASS (499 assertions)`，两次 `make host-test` 都无失败（`green/rv2/`）。
  - 10 个 hypervisor 构建配置（qemu_linux、qemu_linux_smmu、qemu_svm、qemu_svm_smmu、qemu_svm_ptreset、rk3588_linux、rk3588_linux_smmu、x86_svm、x86_vmx、static）0 警告（`green/rv/builds.log`）。
- **变异**（`green/mutants.txt`）：
  - 评审补充后的一轮：33 个（M 系列 22 个，加频率限制与 ARI 的 N1–N9 共 11 个），32 个被抓到。M23（AF FLR 不要求 TP）存活：没有“有 AF FLR 无 TP”的夹具，Linux 也拒绝这种 AF 复位。M1b 在假件改成按时间清 TRPND 后被抓到。
  - BAR 写回一轮：8 个（R1–R8），7 个被抓到。R6（VF 也写回）存活，在这里等价：VF 的 BAR 读自记录，Interrupt Line 只读。
  - 最早一轮 22 个（20 个被抓到）已被以上两轮取代。

### QEMU 场景：`test-qemu-ptreset`

- **怎么做**（`tests/svm/cases/ptreset.c`，已进 `make test`）：QEMU 的 igb（有 FLR）在 00:04.0，运行期分配给 VM1；它的链路对端是 VM1 自己静态持有的 e1000（00:05.0），两者接在一个没有别的端口的 QEMU hub 上，帧不出 QEMU。
  1. 第 1 次启动：Service VM 销毁 VM1、重建、分配 igb、启动。
  2. 第 2 次启动（“A”）：给 igb 一个 7 个缓冲的接收环、接收队列关着，从对端发一帧，QEMU 把它扣住；A 关总线主控、开队列后停住。VM1 被销毁（两者都被静默，SMMU 域释放），再重建、再分配。
  3. 第 3 次启动（“B”）：把 A 的环和缓冲清零，**只**打开总线主控，统计那段内存被写了多少字；再像 A 一样布置 igb，然后 Service VM 对 VM1 做 HC_VM_RESET（即 Guest 重启，igb 留下、被静默）。
  4. 第 4 次启动：同样检查。
- **“另一个 VM”的含义**：B 是同一个槽里新建的 VM，背后是同一块 RAM，所以 A 的地址在 B 里有效。它证明的是“下一个所有者”的内存被写，不是另一个 VM 号。
- **结果**（`rk3588-gates/ptflr/red/`）：
  - 修复前：6 次中 6 次失败，第 3、4 次启动都打印 `kept=1`、`written=7`（igb 留着 A 的环，把扣住的帧写进 B 的内存）。
  - 带修复的树：`series-fix` 5 次、`series-green` 3 次都 ALL PASS，打印 `kept=0`、`written=0`。

### 门禁、上板与评审

- 最终提交为 52997ffe（修复）与 c1c49ea7（测试），以下结果都用这份 hypervisor 得到。镜像与 DM 不变。
- D，全部通过：`make test`、`make test-linux` ×2、`make test-x86`、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次；含 igb 与 VF 的借出、归还、再借）、
  30 分钟 soak、`dm_tee`。
- **门禁中发现并修复的回归**：PF 复位后，SR-IOV 能力里的 VF BAR 读成 0，VM1 重启后 Linux 把它们重新分配到别的地址，而门禁没有报错。
  现在复位后一并写回，`make test-linux` 也会比对 VM1 重启前后的 PF 与 VF BAR。
- 耗时：带 igb 的销毁或重启约 102 ms，不带设备约 2 ms（`ptreset` 的计时）。
- 没有覆盖：复位忙等期间，同一 pCPU 上另一个 VM 正在等暂停确认的情形。
- RK3588（2 次上电）：只读确认 RTL8125 既没有 FLR 也没有 AF FLR，所以板上只静默、不复位；VM1 重启后网卡仍可用，BAR 地址不变，Linux 回归通过。
  之后的 VF BAR 改动只对有 SR-IOV 且能复位的 PF 生效，在板上不会执行，没有再上板。复位本身只在 QEMU 上验证过，没有真机证据。
- 独立评审两轮：都是 PASS。第一轮指出 Guest 反复重启会拖住同一 pCPU 的其他 VM，已加频率限制；第二轮指出静态 VM 的例外过宽，记为已知缺口 6。
  评审后的 VF BAR 写回没有再单独评审，由 host 测试、变异测试和上面的门禁覆盖。

## 已知缺口

1. **两种复位都没有的 function 只做静默**（QEMU 的 edu、e1000e），旧 DMA 环仍留在设备里，打印一行。按决定照常可分配（同 Linux vfio），是 ADR-0043 记下的接受的风险；升级路径是 PM 复位（`No_Soft_Reset` 为 0 时）或显式选择才可分配。
2. **PM 复位（D3hot → D0）与总线复位不做**。PM 复位按 function 进行，可以作为下一步；总线复位会波及同一总线上的其他 function。
3. **ReBAR 与 Link Control 不恢复**：带 Resizable BAR 的设备 FLR 后回到默认大小，可能与已放好的 BAR 冲突（现有板子没有）；链路相关位凭记忆不受 FLR 影响，没有核对规范原文。
4. **VF 借出期间归还的 PF**：不复位，记为欠复位，VF 还回之前谁也拿不到它；VF 还回后要等下一次 assign 的重试才复位。
5. **RK3588 的错误应答未设置**：`pci_dwc.c` 没有配置根复合体对复位期间配置读的错误应答。若它把这类应答变成 SError 而不是全 1，复位后的轮询就会出错。板上行为未核实。
6. **静态 VM 拿回运行期分配的 function 时可能没复位**：重启后不到约九个复位耗时又被销毁或 deassign，再分配给同一个静态 VM，就按例外原样接回，旧环还在。
   只伤这个 VM 重建后的自己（同一份静态配置、同一块 RAM），与修复前相同，不跨 VM。需要时把例外收窄到静态表里的 function。
