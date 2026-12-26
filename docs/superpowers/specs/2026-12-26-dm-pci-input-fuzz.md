# DM：PCI 侧不可信 Guest 输入的随机测试

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

DM 的随机测试（[前一片](2026-12-26-dm-guest-input-fuzz.md)）只覆盖 virtio-mmio 的后端和两个 RTC，在那里找到了越界写、空指针和无上限循环。
Guest 同样能任意写的 PCI 侧没有覆盖：PCI 配置空间与 BAR、virtio-pci 传输层（含 MSI-X）、xHCI（寄存器、上下文、各类环）、ivshmem。

## 方案（已按 RED 的结果定稿）

- 沿用 `tests/host/dm_fuzz_test.c` 的做法：真实的 DM 源文件、假的 HSM 与主机端、可按种子重放、ASan 与 UBSan；不另造框架。
- 检查项：不越界、不崩溃、每轮循环的工作量有上限、复位后回到初始状态、复位或停止后不再写 Guest 内存。
- 发现的缺陷在同一片修复，按根因合并；修复牵涉面过大的记成已知缺口。

### 找到的缺陷与决定

- **F1（高）**：Guest 重启时 DM 只复位 virtio，xHCI 继续按旧环运行。借出设备或 tablet 之后的完成会把数据和事件写进重启后的 Guest 内存。
- **F2（中）**：Guest 重启后，配置空间、BAR 与 MSI-X 仍是旧 Guest 设的值。
- 根因相同：PCI 设备没有复位入口。决定：
  - `pci_vdev_ops` 增加可选的 `vdev_reset`；PCI 核心增加一个总线复位函数，把配置空间、BAR、MSI-X、中断线恢复到 VM 创建完成时的状态，~~再调用~~各设备的 `vdev_reset`（2026-12-26 补：实现中 `vdev_reset` 在恢复配置空间之前调用，见“复位的实现”）。
  - xHCI 用现有的控制器复位实现它；ivshmem 的 BAR2 在 VM 处于 CREATED 时重新映射，不再另行暂停。
  - 只在 Guest 重启路径（`launch.c` 的 GUEST_RESET）调用，顺序在 VM 暂停并回到 CREATED 之后、重新装载内核之前。退出路径不再跑主循环，是否需要由实现时核对（2026-12-26 补：已核对，不调用）。
  - 参照 ACRN `vm_reset_vdevs`，但不做 deinit / init：借出的 USB 设备不能在重启时还给宿主驱动。

只记录不修：L1 同一端口被两个 slot 引用时，控制请求的结果可能交给另一个 slot（只伤 Guest 自己）；L2 BAR 冲突与 ivshmem 分半写时每次一行日志，Guest 可刷屏；
L3 BAR 地址由 hypervisor 的窗口检查兜底；L4 已有 `ponytail:` 注释写明的限制。

不做：vhost 的内核侧、物理设备直通的配置空间（真机上不做随机写）、hypervisor 侧（已有 pfuzz）。

时间盒：RED 一轮、修复一轮、评审补充一轮。到期未覆盖的模块写进已知缺口。

## 验证

host 测试（长种子在 D 上以普通进程运行）；若改了 DM 产品代码，则换镜像并跑两种架构的 Linux 与 DM 门禁和 RK3588 回归。

## Guest 能碰到什么

RED 逐项读了代码（证据在 `rk3588-gates/dmpci/red/scope.md`），下表是简表：

| 面 | 已有的约束 | 缺口 |
|---|---|---|
| 配置空间 | 宽度、对齐、越界访问；头部只有可写位能写；能力链只读，只开放 MSI-X 的 Enable / Mask；BAR 只接受 4 字节写 | 重启不复位（F2） |
| BAR sizing 与移动 | 全 1 表示 sizing；64 位 BAR 分两半；冲突时移出 MMIO 表，之后补回 | 地址不受窗口约束（L3）；冲突日志（L2） |
| MSI-X 表与 PBA | 索引小于 `table_count`；只接受 4 字节对齐；PBA 只读；unmask 时补发挂起的消息 | 重启不复位（F2） |
| virtio-pci | `queue_sel` 越界得 NULL；向量号检查；Q_SIZE 为 2 的幂、不超过 qmax、只在禁用时可写；notify 要求 DRIVER_OK 和队列已使能 | 无 PCI_CFG 能力（`ponytail:`） |
| xHCI 寄存器、上下文 | 只接受对齐的 4/8 字节写；CONFIG 至多 8；32 个上下文整段在 Guest 内存里；slot 状态机 | — |
| xHCI 环 | 一次门铃至多 4096 个 TRB（含 Link）；TD 至多 2064 个 TRB、1 MiB；缓冲不在 Guest 内存时 HSE；ERST 单段、16..4096 项 | 同端口两个 slot（L1）；单段 ERST（L4） |
| 借出的 USB 设备 | 控制 URB 的布局；每轮至多一次同步调用；取消前先回收已完成的 | 重启不取消（F1） |
| ivshmem | 门铃只认 peer 0；BAR2 跟随移动和解码位，改映射时 VM 已暂停 | 映射窗口由 hypervisor 校验（L3）；分半写的日志（L2） |

scratchpad：HCSPARAMS2 报 0 个，DM 不读 DCBAA[0]，没有这个面。

## 随机测试：`tests/host/dm_pci_fuzz_test.c`

- **为什么另起文件**：`virtio_pci.c` 与 `virtio_mmio.c` 都定义 `virtio_attach` / `virtio_reset_all`，不能链进同一个二进制。dm_fuzz 的几个小工具直接复制，不抽公共头。
- **真实源码**：`pci_core`、`mem`、`virtio_pci`、`virtio`、`virtio_vq`、`dm_later`、`virtio_rnd`、`virtio_input`、`xhci`、`usb_tablet`、`usb_pt`、`ivshmem`，开 ASan 与 UBSan。
- **假件**：HSM 的 vmmapi 桩；按 Linux 6.12 `proc_do_submiturb` 校验 URB 的 usbfs；`fork` 直接失败（不起 keeper）；evdev 用 socketpair。主循环按 `serve()` 建模：每次 Guest 访问前先跑一轮就绪的源。
- **生成器**：固定种子，偏向 xHCI（约 7/16），其余 virtio 3/16、PCI 2/16、ivshmem 1/16、主机侧 2/16、Guest 重启 1/16。
  大多按 Linux 驱动的顺序把设备带起来（slot 使能、端点运行、控制请求挂在 usbfs 上），然后改写 TRB（包括 usbfs 上在途的那个）、把环和上下文指到 RAM 末尾、写垃圾寄存器与 BAR。
- **环境变量**：`DMPCIFUZZ_SEED`、`DMPCIFUZZ_STEPS`、`DMPCIFUZZ_SKIP`（1 跳过 Guest 重启，2 跳过其中的配置空间比较）、`DMPCIFUZZ_LOG`。

### oracle

1. 没有 ASan / UBSan 报告；每步 10 s 看门狗。
2. 每次访问、每轮循环至多 2^17 次映射。
3. 每轮循环（含其后一个 io_req）至多一次 usbfs 同步调用，没有同步的 `USBDEVFS_CONTROL`。
4. 只提交 usbfs 接受的 URB；在途或未回收的不能再提交。
5. ivshmem 的 BAR2 只映射在它解码的位置，只有一个；VM 存在后只在暂停时改。
6. 停止之后（xHCI 清 R/S 或 HCRST、virtio-input status 0、Guest 重启）逐字节比对 Guest 内存，不能有写入。
7. 复位后回到初始值：xHCI 寄存器、virtio common 字段；Guest 重启时还有配置空间和 MSI-X 表项的 mask。
8. 每 4096 步做一次已知正确的请求：tablet 与借出设备的 GET_DESCRIPTOR、virtio-rnd 的 16 字节请求都要完成。
9. 覆盖下限：默认种子必须走到 configured 端点、两类控制传输、data、三类 URB、多次同步调用、MSI-X 消息、BAR 移动、HCRST 和 Guest 重启。

### 覆盖

默认种子 `0x5eed0002`、30000 步、开着 Guest 重启（`green/ht-0f67772a.txt`）：

| 计数 | 值 |
|---|---|
| slots / addressed / configured | 855 / 798 / 742 |
| 控制传输成功（tablet / 借出设备） | 163 / 192 |
| data 成功 | 76 |
| URB（ctrl / bulk / int） | 346 / 124 / 143 |
| landed / discarded | 613 / 291 |
| 同步调用 | 160 |
| HCRST / Guest 重启 | 489 / 232 |
| MSI / BAR 移动 / 映射 | 4974 / 766 / 2614 |
| quiet 检查 / HSE | 1371 / 2 |

## 发现

- **F1、F2**：见上文。RED 的定向用例 `reset_xhci_case` 2 条、`reset_cfg_case` 1 条断言失败；随机测试在默认种子第 42 步报 `xHCI register 0x20 is 0x5 after the DM's guest reset`。
  F2 的首个差异是 slot 1 的 BAR4：`0x10100004`，初始为 `0x10000004`。
- **修复中又发现两处**：
  1. **复位本身结束了设备已完成的传输**。控制器复位要取消每个设备的传输；借出设备的取消先回收 usbfs 已完成的 URB，让它像端点停止前那样完成。
     而这时控制器还在运行，于是这些 TD 连同数据和事件，落在正被复位的环上。DM 替旧 Guest 做的复位正是这个状态。
     修复：复位先清 R/S，此时回收到的传输不结束任何 TD，只释放端点。Linux 在设 HCRST 之前先停控制器，Guest 自己的复位不受影响。
  2. **INTx 的线状态被保留，新 Guest 的第一个中断发不出去**。hypervisor 在 `vm_reset` 时释放 DM 的线（`dm_lines_off`），之后 DM 发的 LOW 被拒；
     DM 仍记着线是高的，于是新 Guest 的第一个 HIGH 被当成重复而不发。修复：总线复位时忘掉 `asserted` 和 `driven`。

## 复位的实现

```mermaid
sequenceDiagram
    participant L as launch.c
    participant H as hypervisor
    participant V as virtio_reset_all
    participant P as pci_reset_all
    participant D as 各 PCI 设备
    L->>H: vm_pause_quiesced，VM_RESET（CREATED，DM 的线被释放）
    L->>V: virtio 设备回到 status 0
    L->>P: 总线复位
    loop 第一遍：每个设备
        P->>D: vdev_reset
        P->>P: 全部 BAR 移出 MMIO 表
    end
    loop 第二遍：每个设备
        P->>P: 恢复配置空间与 BAR 地址，复位 MSI-X 与 INTx
        P->>P: MEMEN 开则 BAR 回到 MMIO 表
        P->>D: vdev_vm_created
    end
    L->>L: 重新装载内核，VM_START
```

- **快照**：`pci_vm_created` 记下每个槽的配置空间和 BAR 地址。`main.c` 在 `launch_create` 之前加完所有设备，所以这就是 DM 的“固件”留下的状态。
- **两遍**：第一遍把所有 BAR 先移出 MMIO 表，第二遍再放回。否则旧 Guest 挪到别人原位上的 BAR 会挡住那个设备回家。
- **MSI-X**：Enable 与 Function Mask 清零，PBA 清零，每个表项清零并置 mask。
- **INTx**：`asserted`、`driven` 清零（见发现 2）。
- **各设备**：

| 设备 | 做法 |
|---|---|
| xHCI | `vdev_reset` 即 HCRST：先停控制器，usbfs 上在途的请求丢弃；借出设备与 tablet 仍连在原端口 |
| ivshmem | `vdev_reset` 只把 `live` 清零，BAR 回家时只记位置；`vdev_vm_created` 把 BAR2 映射回原位，不暂停（VM 已是 CREATED） |
| virtio-pci | 没有 `vdev_reset`（`virtio_reset_all` 已做）；门铃的 ioeventfd 跟着 BAR 走 |

- 只在 GUEST_RESET 路径调用，在 `virtio_reset_all` 之后；退出路径不调用，那时主循环已不再运行。
- 不做 ACRN 的 deinit / init：借出的 USB 设备在重启时保持借出。

### 新 Guest 看到什么

- xHCI 停着（USBCMD 0、USBSTS HCH），端口上的设备仍连着，由新内核重新枚举；旧环上不会再有写入，也不会向旧的 MSI-X 向量发中断。
- 配置空间与 BAR 回到 DM 分配的值，MSI-X 关闭、所有向量 mask。
- INTx 线低，第一个 HIGH 照常送达。
- ivshmem 的 BAR2 映射在原位；共享内存的内容不清（它属于 Service VM 一侧，推断）。

## 测试

- **随机测试**：上文的 oracle。默认种子在 `make host-test` 里跑。
- **定向用例**（`dm_pci_fuzz_test`，照 `launch.c` 的 GUEST_RESET 路径写的 `vm_reset_devices()`）：
  - xHCI 复位后停着，不往新 Guest 内存写；usbfs 在复位前已完成的请求也一样（`reset_xhci_case(1)`）；借出设备能回答新 Guest。
  - 配置空间、BAR、MSI-X 与初始一致，ivshmem 的 BAR2 映射在原位。
- **PCI 核心**（`pci_core_test` 的 `bus_reset`）：钩子顺序、BAR 挪到别人原位上、MSI-X、留高的线在复位后被拒的 LOW。
- **结果**：三个提交逐个跑 `make host-test` 都通过（`green/ht-*.txt`）；`pci_core` 180 → 191 条断言，`dm_pci_fuzz PASS (seed 0x5eed0002, 30000 steps, 52 assertions)`。评审后 `vmmapi_test` 与 `virtio_pci_test` 又各加了一组用例。
- **植入缺陷**（RED，`red/plant-P*.log`，默认种子、`SKIP=1`）：7 个都被抓到。

| 植入 | 抓到它的 oracle |
|---|---|
| P1 `xhci_wake` 不检查 R/S | R/S 清除后 Guest 内存被写（第 836 步） |
| P2 环上限放大到 2^20 | 一次访问 1048578 次映射（自环 Link） |
| P3 同步调用从不推迟 | 一轮 3 次同步调用 |
| P4 MSI-X 表写不检查 `table_count` | UBSan 越界 |
| P5 HCRST 从 `dcbaap` 起清零 | HCRST 后 USBCMD=5 |
| P6 控制 URB 少 8 字节 | usbfs 拒绝的 URB |
| P7 关解码时不解映射 ivshmem | BAR2 解码在 0、映射在 0x10023000 |

- 修复的变异（`green/mutants.txt`）：两轮共 12 个，除 `bar.sizing`（仅供参考的标志，对应代码已删）外都被抓到，包括删掉 `launch.c` 里的调用、只做一遍、不清 INTx。

### 长种子

D 上 12 个种子（0x100–0x10b），每个 100 万步，开着 Guest 重启，普通进程，不起 QEMU（`green/long-seeds-D.log`）。
全部 `dm_pci_fuzz PASS`，每个 526 条断言、`rc=0`；每个种子约 7.7k–8.0k 次 Guest 重启。二进制的 sha256 与本机 HEAD 构建一致（`95480bb9…`）。

### 门禁、上板与评审

- 镜像只换 `hyper-dm`：arm64 `e4d15fa3` → `4a4a43fb`，x86 `8309a63f` → `27e0f1a3`。hypervisor 二进制不变。
- D，新 DM，全部通过：`make test-linux` ×2、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`、`make test`。
- RK3588（1 次上电）：Linux 回归通过。板上没有借出的 USB 设备，VM2 也不自行重启，复位路径没有在板上跑到。
- 独立评审：PASS。指出没有测试能发现 `launch.c` 里的调用被删，已补；门铃的 ioeventfd 跟随 BAR 复位也补了用例。
- **没有通过的一步**：VM2 读着借出的 U 盘、不关设备直接重启（sysrq b）。未修的 DM 8 次失败 4 次；用本片的 DM，6 次仍失败 2 次，`/dev/sda` 不再出现。
  原因不在本片的复位：真实设备停在上一条命令的状态阶段，Guest 的端口复位没有转发给它。这一步没有放进门禁，见已知缺口 7。

## 已知缺口

1. **L1 同端口两个 slot**：Guest 不发 Disable Slot 就重新枚举同一端口时，两个 slot 共用一个设备，一个 slot 的控制请求结果可能交给另一个。内存安全，只伤 Guest 自己。
2. **L2 日志放大**：BAR 移到冲突地址、ivshmem 的 64 位 BAR2 分半写，每次一行 stderr，速率只受 Guest 退出次数限制。
3. **L3 BAR 地址不在 DM 内校验**：Guest 可把 BAR 写到任何地址，ivshmem 按它去映射；越界由 hypervisor 的 MMIO 窗口检查兜住，本片未测。
4. **L4 已有 `ponytail:` 的限制**：事件环满时 HSE 到 HCRST 才恢复；CRCR 的 stop / abort 被忽略；ERST 单段；usbfs 同步调用的公平性。随机测试都触发过，未见越界或死循环。
5. **未覆盖**：
   - ioeventfd / irqfd 路径（virtio_pci_test 覆盖正常路径）、vhost；
   - 走 PCI 的 blk / net / console / vsock（后端由 dm_fuzz 在 MMIO 上覆盖）；
   - xHCI 的 INTx（桩恒报支持 MSI-X）；
   - 借出设备的拔出、重插、按端口路径借出、多个借出设备、keeper（xhci_test 有定向用例）；
   - hostbridge、x86 CF8/CFC、ECAM 译码，直通设备的配置空间。
6. **hypervisor 侧：VM 重启后直通的 function 不是分配时的状态**。`vm_reset` 经 `pci_vdev_quiesce` 关掉 IO / MEM / bus master、置 INTx Disable、关 MSI / MSI-X，没有 FLR；
   命令寄存器因此与分配时不同，设备内部还留着旧 Guest 的状态。新 Guest 的驱动通常会重新初始化，但没有验证（读代码所得）。
   2026-12-26 补：“通常会重新初始化”不够：igb、igbvf、e1000e、nvme 先开总线主控再复位，运行期分配的 function 换主时会跨 VM。现在静默时做 FLR，见[直通设备复位](2026-12-26-pt-device-reset-on-reboot.md)；两种复位都没有的 function 仍只静默，按决定照常可分配。
7. ~~**Guest 的 USB 端口复位不到达借出的设备**（早已存在）：设备停在传输中途时，Guest 重启或出错恢复都可能找不回它。另开一片处理，上面那一步门禁随它合入。~~
   2026-12-26 补：已修，读盘时重启的一步已进 Linux 门禁，见[端口复位](2026-12-26-dm-usb-port-reset.md)。
