# DM：Guest 的 USB 端口复位转发给借出的设备

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

Guest 对根端口做复位，或发 Reset Device 命令时，DM 只复位自己的 xHCI 模型，借出的真实设备不知情。
VM2 正在读借出的 U 盘时不关设备直接重启，约一半次数重启后 `/dev/sda` 不再出现。来源：[DM PCI 侧随机测试](2026-12-26-dm-pci-input-fuzz.md)的门禁（已知缺口 7）。

同一缺口也影响不重启的情形：Guest 驱动靠端口复位恢复出错的设备，现在恢复不了。

### 原因：跟踪记录

PCI 片在 D 上给失败的一次（diag-A1）打开了 QEMU 的 `usb_msd_*` 与 `usb_xhci_port_reset` 跟踪（`rk3588-gates/dmpci/gate/sum`）：

- 旧 Guest 最后一条 READ（tag 0x51）：`cmd_submit`，`data_in 131072/131072`，`cmd_complete status 0`，但**没有 `send_status`**。CSW 没被读走，QEMU 的 usb-storage 仍停在状态阶段。
- 新内核：`usb_msd_maxlun` 这个控制请求正常，之后再没有 `cmd_submit`，bulk OUT 上的新 CBW 不被接受。
- 新内核连做 4 次复位（Service VM 外看到 4 行 `usb 2-1: reset SuperSpeed USB device`），QEMU 里既没有 `usb_msd_reset`，也没有 `usb_xhci_port_reset`；Service VM 的 dmesg 里 2-2 也没有复位。
- 通过的一次（diag-B1）：重启前最后一条命令以 `send_status` 结束，设备回到 CBW 阶段，新内核的 INQUIRY 等都能通过。
- 结论：sysrq 落在数据阶段与 CSW 之间时，真实设备停在状态阶段；Guest 的端口复位只在 DM 的模型里处理，`usb_pt.c` 没有 `USBDEVFS_RESET`。
- 次数：PCI 片的 DM 上，4 次门禁运行失败 1 次（rb-1），2 次诊断运行失败 1 次（diag-A1）。

## 决定（已按 RED 的核实定稿）

- **每次端口复位（PORTSC.PR）都转发**为 usbfs 的 `USBDEVFS_RESET`。不能只在设备有地址时转发：重启后第一次复位时模型的地址已是 0，而真实设备正停在上个 Guest 留下的状态。
- **顺序**：丢弃该设备的全部 URB（含 EP0）→ 逐个 RELEASEINTERFACE → RESET → DISCONNECT_CLAIM。
  usbfs 没有 pre_reset / post_reset，认领着复位会被 usbcore 强制解绑，再让 Service VM 自己的驱动绑上；先释放就不会。
- **额度**：与 `SET_INTERFACE` / `CLEAR_HALT` 共用“每轮至多一次同步调用”。推迟期间 PORTSC 读出 PR=1、PED=0、PRC=0，不发事件；完成后 PR=0、PED=1、PRC=1，发一个端口事件。
- **旧 TD**：从 PR 开始到 Guest 发 Reset Device 或 Address Device 为止，该槽位的端点停住，不得把旧 TD 再提交给设备。
- **失败**：RESET 返回 ENODEV 走现有的拔出与重插路径；重新认领被拒，则把全部接口还给 Service VM，设备离开端口。
- tablet 在端口复位时回到配置 0、protocol 1 和初始 idle。
- **不转发**：Reset Device 命令（xHCI 规定不作用到总线，Linux 在每次端口复位后紧接着发它）；HCRST 与 VM 重置（之后的端口复位会做）；WPR（模型不支持，Linux 不会对我们的端口发）。

已知限制：复位通常约 0.1–0.15 s，设备不应答时最坏约几十秒到一分钟，期间 DM 主循环停住。用 `ponytail:` 注释写明，改成 worker 线程的条件是出现这样的设备。
Guest 反复复位端口时，每轮主循环做一次真实复位：只拖慢它自己的 I/O，但 Service VM 的内核每次记一行日志，数量没有上限。
Guest 设置与当前相同的配置值时，请求仍不会到达设备（既有行为，不在本片）。

不做：hub、挂起与恢复。

## RED 改正了计划的哪些地方

RED 对照 Linux 6.12.103 的 usbcore、libusb 的 `op_reset_device`、QEMU usb-host 和 ACRN 核实了计划（`rk3588-gates/usbreset/red/scope.md`）：

1. **复位前必须先释放接口**。原计划是“复位后重新认领”。但 6.12 的 `USBDEVFS_RESET` 会强制解绑仍认领的接口、置 `needs_binding`，复位后同步 probe Service VM 自己的驱动（usb-storage 会开始扫描 SCSI）。
   自愿释放的接口不会被重新绑定。重新认领用 `DISCONNECT_CLAIM`，它能踢掉其间绑上来的驱动；`CLAIMINTERFACE` 会以 EBUSY 输掉。
2. **先丢弃所有 URB，包括 EP0 的**。被杀的 URB 仍要回收，它们的完成不能结束 Guest 的 TD。
3. **复位前已敲门铃的 TD 不能再提交**：它正是让 bulk-only 卡住的那个协议状态。所以 PR 起该槽位的端点停住，到 Reset Device 或 Address Device 为止。
4. **推迟期间的端口状态**原计划没写：PED、事件、HCRST、控制器已停、DM 退出时各是什么。
5. **Reset Device 命令不转发**：xHCI 规定它不上总线，QEMU 也不复位设备；Linux 每次 PR 后都发它，转发就会复位两次。
6. **耗时上限**原计划没写，见“限制”；现有的 `ponytail:` 注释“一轮可能等 5 s”要一起改。
7. **WPR** 原计划没提：模型不处理，Linux 不会对我们的端口发，记成 `ponytail:`。

## 复位的实现

```mermaid
sequenceDiagram
    participant G as Guest 驱动
    participant X as xhci.c
    participant P as usb_pt.c
    participant U as usbfs
    participant L as dm_later
    G->>X: PORTSC.PR=1
    X->>X: PR=1、PED=0；该端口的 slot 置 port_reset
    X->>P: reset()
    alt 本轮额度已用
        P-->>X: -EAGAIN（reset_deferred）
        L->>P: 下一轮 pt_next_pass
        P->>X: wake(USB_WAKE_RESET)
        X->>P: reset()
    end
    P->>U: DISCARDURB 并回收（pt_drain）
    P->>U: 逐个 RELEASEINTERFACE
    P->>U: USBDEVFS_RESET
    P->>U: 逐个 DISCONNECT_CLAIM
    P-->>X: 0
    X->>X: PR=0、PED=1、U0
    X-->>G: PRC 与 Port Status Change 事件
    G->>X: Reset Device / Address Device（清 port_reset）
```

- **接口**：`usb_dev_ops` 增加可选的 `reset`。返回 0 表示完成（其间设备可能已离开端口），`-EAGAIN` 表示等待，之后设备以 `wake(u, USB_WAKE_RESET)`（0x100）通知控制器再问一次。
- **额度**：`pt_sync_ok` 改成接收一个推迟标志；复位用自己的 `reset_deferred`，与 EP0 的 `deferred` 分开，共用同一个 `pt_spent`。下一轮的 `pt_next_pass` 唤醒两类等待者。
  额度允许时，复位就在 Guest 写 PORTSC 的那次 MMIO 处理里做完，这个 vCPU 一起等。
- **丢弃**：`pt_drain` 先 `pt_cancel(-1)`，再回收到没有在途 URB 为止。usbfs 要等端点停下才完成被丢弃的 URB，所以每次等待至多 `PT_CTRL_MS`（1 s）；仍未回收的由之后的释放或复位杀掉，稍后回收时不结束任何 TD。
- **复位后**：设备保持原配置，各接口回到备用设置 0，halt 与 data toggle 清除，DM 不需另行跟踪。
- **tablet**：`tablet_reset` 把配置、protocol、idle 恢复初值。
- 已归还接口的设备（DM 退出中）：`reset` 什么也不做，直接完成。

### 等待期间的端口状态

| 情形 | PORTSC 与事件 |
|---|---|
| 复位等待中 | PR=1、PED=0、PRC=0，无事件；再读或再写 PR 不产生第二次复位 |
| 完成，控制器运行 | PR=0、PED=1、PLS=U0、PRC=1，一个 Port Status Change 事件 |
| 完成，控制器已停（R/S=0） | 同上，只置 PRC，不发事件 |
| 等待中 HCRST 或 VM 重置 | 按控制器复位的结果：只有 CCS，无 PR / PED / PRC，无事件 |
| 等待中设备拔出 | 端口清空（含 PR），一个 Connect Status Change；不复位 |

### 失败路径

- **RESET 返回 ENODEV**（设备没了，或描述符变了要重新枚举）：按拔出处理（`pt_lost`），端口清空；重新出现时走既有的 uevent 重插路径，按节点借出的仍核对身份。
- **RESET 返回其他错误**：打印 `dm: usb-pt <端口> reset: <错误>`，照常重新认领。
- **某个接口认领不回来**：打印 `dm: usb-pt <端口> reset: interface N not taken back`，全部接口还给 Service VM（别人已占住的那个不动），设备离开 Guest 的端口（CCS=0、CSC）。
- **DM 在释放与认领之间被杀**：keeper 手里仍是同一组接口，照常 `USBDEVFS_CONNECT` 归还。

### Guest 看到什么

- 枚举（包括重启后）的每次端口复位都会复位真实设备，通常多约 0.1–0.15 s；PR 在这段时间保持 1。
- 复位后设备从默认状态重新开始：重启前卡在状态阶段的 U 盘能被新内核重新枚举。
- 复位前敲过门铃的 TD 不再到达设备，也不会以成功结束。
- Service VM 的内核每次复位打印一行 `usb 2-2: reset SuperSpeed USB device number N using xhci_hcd`。门禁从第一次借出起就把 Service VM 控制台的 printk 调低。

## 测试

- **xhci_test 的假 usbfs** 按 6.12 建模 `USBDEVFS_RESET`：强制解绑仍认领的接口并 probe Service VM 驱动，在途 URB 以 -ENOENT / -ESHUTDOWN 落地，描述符变化时 ENODEV；
  RELEASEINTERFACE 真的清认领位；DISCONNECT_CLAIM 能从 Service VM 驱动手里夺回接口；CLAIMINTERFACE 遇到已绑定的接口返回 EBUSY；被丢弃的 URB 可以晚一些才完成。
- **用例**：
  - 三个端点都有在途 URB 时 PR：完成前无事件；恰好一次 RESET，此时无在途 URB；先释放、后 DISCONNECT_CLAIM；Service VM 驱动没有 probe，晚到的绑定被夺回；旧 TD 既不成功也不重提；之后 Reset Device、Address Device、GET_DESCRIPTOR 正常。
  - 额度：本轮已用于 CLEAR_HALT 时 PR 等待；两个借出设备在同一轮被复位端口，分两轮各复位一次；等待期间 usbfs 完成的传输不结束 TD。
  - HCRST、控制器已停、认领被拒、描述符变化、等待期间拔出、等待期间 DM 退出、DM 在释放与认领之间被杀。
  - tablet 复位后回到配置 0、protocol 1、初始 idle。
- **dm_pci_fuzz 的假 usbfs** 也有 `USBDEVFS_RESET`：计入每轮一次的额度，复位时还有在途 URB 就判失败。
- **Linux 门禁**（arm64 `make test-linux`）：VM2 两个读盘循环在途时 sysrq b 重启，同一个 DM 把盘带回，两段数据都能读回，VM2 dmesg 无 xHCI / USB 错误，DM 日志只有白名单里的行。

结果（`rk3588-gates/usbreset/`）：

- RED：`xhci_test` 1531 条断言，11 条失败；其余 94 个二进制通过（`red/host-test-red.log`）。
- 三个提交逐个跑 `make host-test` 都通过：`xhci` 依次 1447、1447、1569 条断言（评审补测后 1584）；`dm_pci_fuzz PASS (seed 0x5eed0002, 30000 steps, 52 assertions)`。
  这些运行在 rebase 之前的同内容提交上（7a9e4dd6、0bc78069、2ce2af14，基于 55f6d835）；rebase 到 7d40b905 后 `devicemodel/` 与 `tests/host/` 不变，只差 PCI 片钉住的镜像 sha256。
- 长种子：D 上 4 个种子（0x200–0x203），每个 100 万步，全部 `dm_pci_fuzz PASS`（526 条断言）；同步调用约 2.76 万次，PCI 片约 0.54 万次，多出的是复位。
- 变异（`green/mutants.txt`，19 个）：18 个被抓到；U11（Reset Device 不结束停住，Address Device 仍会）存活。
  Linux 总在 Reset Device 之后发 Address Device，后者也会结束停住；spec 两个都写了，所以两个都保留。

### 门禁、吞吐、上板与评审

- **读盘时重启**：连续 14 次全部恢复（10 次门禁运行，其中 2 次用最终的 DM；4 次带 QEMU 跟踪）。未修时 8 次失败 4 次（`dmpci/red/gate-step-*.log`）。
  带跟踪的 4 次里有 3 次重启时命令确实被切断，其中 2 次正是原先会失败的“数据已读、状态未读”；每次重启后 QEMU 都记到一次端口复位和一次 usb-storage 复位。
- 镜像只换 `hyper-dm`：arm64 `4a4a43fb` → `5382cb29`，x86 `27e0f1a3` → `a4fe6a9a`。hypervisor 二进制不变。
- D，最终的 DM，全部通过：`make test-linux` ×2、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`、`make test`。
- 新旧 DM 交替各 3 次的中位数：枚举 1.83 → 1.99 s（每次都慢约 0.16 s，即真实复位的代价）；读 7.09 → 7.20 MB/s，写 16.47 → 16.56 MB/s，看不出损失。
- RK3588（1 次上电）：Linux 回归通过。板上没有借出的 USB 设备，复位路径没有在板上跑到。
- 独立评审：PASS。指出重新认领失败时只归还了一部分接口，已改为全部归还并补了三接口的用例；另补 RESET 返回其他错误的用例。

## 限制

1. **设备不应答时，一次复位最多阻塞约一分钟**：4 轮端口初始化，每轮至多 5 次 800 ms 的复位和若干 5 s 的描述符读取，之后 SET_CONFIGURATION 和每个接口的备用设置各 5 s。
   这期间 DM 主循环和发起写的 vCPU 都停着。设备真的这样慢时，改成 worker 线程（`usb_pt.c` 头部的 `ponytail:` 注释）。典型情况约 0.1–0.15 s。
2. **WPR（USB3 warm reset）不处理**：Linux 只对处于 SS.Inactive 或 Compliance 的链路发，模型从不报告这些状态（`xhci.c` 的 `ponytail:` 注释）。
3. **SET_CONFIGURATION 设为当前值**：DM 直接回成功，请求不到达设备，它隐含的“各接口回到备用设置 0”也不发生。端口复位本身会让接口回到 0，所以只影响不复位端口、只发 SET_CONFIGURATION 的 Guest（既有行为）。
4. **tablet 留着的滚轮步数**：端口复位恢复配置、protocol、idle，但不清持有的报告；旧 Guest 没读走的滚轮步数会交给新 Guest。
