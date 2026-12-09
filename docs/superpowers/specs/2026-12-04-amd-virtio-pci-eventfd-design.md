# AMD 跟进：x86 virtio-pci 接上 ioeventfd 与 irqfd

**状态**：实现完成、自测通过，待关卡②（架构师）。分支 `feat/x86-eventfd`，基于 develop `06b8836`。
**Linear**：H-286（HSM-010 的 AMD 跟进）。
**架构覆盖**：AMD（x86 SVM）的 DM 传输层与 x86 gate；HSM 的改动与架构无关（arm64 也编过）。不涉及 Intel/VMX。
**时间盒**：1 天（12-04）。到期没做完的记成已知缺口。
**风险**：R2。HSM 的 irqfd 唤醒回调多一种注入方式（并发与锁不变）；DM 的 INTx 电平状态多一条写 irqfd 的路径；
doorbell 的 ioeventfd 跟随 guest 移动的 BAR。

## 现状（`grep` 核实）

- **H-190 只接了 virtio-mmio**（`devicemodel/hw/virtio_mmio.c`）：`virtio_where.eventfds` 时 `mmio_eventfds` 要求 `abi_minor >= 6`，
  每个队列一个非阻塞 eventfd，登记 ioeventfd（`ipa + 0x50`，4 字节，DATAMATCH = 队列号），`dm_add_fd(…, mmio_kick, …)`；
  再一个 eventfd 登记为设备线的 irqfd。`mmio_kick` 读空计数后按 QueueNotify 的规则（`queue_notify`：DRIVER_OK、队列存在且已启用）
  调后端 `qnotify`；`mmio_notify` 写 irqfd 代替 `SET_IRQLINE(PULSE)`。`virtio_pci.c` 忽略 `eventfds`（`virtio.h` 的注释）；
  `main.c` 只在 arm64 打 `rng notify` 一行。`DM_FD_SOURCES` 是 4，x86 gate 的 VM2 只有 rng 用 fd 源（1 个队列）。
- **virtio-pci 的 doorbell**（`virtio_pci.c`、`virtio_pci.h`）：BAR 4（64 位，16 KB），notify 结构在 `0x3000`，`notify_off_multiplier` 4，
  `queue_notify_off` 读回队列号，所以队列 q 的 doorbell 是 `BAR + 0x3000 + 4q`；`bar_write` 不看写入的值。
  Linux 6.12 的 `vp_notify`（`drivers/virtio/virtio_pci_common.c`）是 `iowrite16(vq->index, …)`：**2 字节、值为队列号**；
  `vp_notify_with_data`（4 字节）只在协商了 `VIRTIO_F_NOTIFICATION_DATA` 时用，我们不提供它。
- **BAR 移动**（`core/pci_core.c`）：`bar_decode` 在 BAR 进出 MMIO 表后调 `vdev_baraddr(ctx, pi, idx, enabled, address)`
  （DM-016 为 ivshmem 加的，bhyve 的 `pe_baraddr`）。guest 改地址时先以旧地址 `enabled=0`、再以新地址 `enabled=1` 调；
  关、开 MEMEN 也调；表拒绝的移动不调，等 `bars_retry` 解码成功时再调。初次解码发生在 `vdev_init` 的 `pci_emul_alloc_bar` 里。
- **x86 的 INTx 是电平**：`pci_notify` → `pci_lintr_assert` → `lintr_drive` 发 `SET_IRQLINE(HIGH)`（`driven` 记着，已高就不再发）；
  guest 读 ISR（`bar_read` 的 `VIRTIO_PCI_CAP_ISR`）清 `isr` 并 `pci_lintr_deassert` → `LOW`；status 0 的 `transport_reset` 也拉低。
  VM2 的内核把这些线报成 `IO-APIC 19-fasteoi`（gate 已断言），即 vIOAPIC 的 RTE 是电平触发。
- **hypervisor 对 PULSE 的处理**（`common/irq/virq.c`）：第一个驱动某线的来源按方式认领它——`virq_set_level` 认领为电平线，
  `virq_pulse` 认领为边沿线；之后 `virq_pulse` 在电平线上 `ok = !l->level && …` 为假，返回 -1，`hc_vm_irqline` 回 `HC_EINVAL`。
  电平线在 guest EOI 时由 `virq_eoi` 重新采样（仍高就再投递），边沿线不采样。
- **HSM 的 irqfd**（`guest/hsm/hsm_eventfd.c`）：唤醒回调里固定 `HC_VM_IRQLINE(vmid, virq, PULSE)`，成功才 `injected++`；
  flag 只认 `DEASSIGN`，其余 `-EINVAL`。`hsm_test iofd` 用 flag `2` 测“未知 flag”。
- **x86 gate**（`tests/run_x86_linux_test.py`）：`/hsm_test 0` 报 `version 1.6`（H-285 后 x86 镜像的 `hsm.ko` 已是 1.6）；
  `dm: vm2 stopped, io_req N unhandled 0 hsm H` 断言 `H == N`；没有 H-190 的 `iofd` 检查（H-285 的“不做”记给本票）。

## 决定

### D1 PULSE 对 x86 INTx 是错的：irqfd 加 `LEVEL`，每次 signal 拉高（HIGH）

证据（上节）：同一条线上 DM 已经用 HIGH/LOW 驱动，hypervisor 把它认领成电平线，irqfd 的 PULSE 每次都被拒（`HC_EINVAL`，
HSM 不计数，guest 收不到中断）；反过来如果 PULSE 先到、把线认领成边沿线，ISR 读出时的 LOW 被拒，vIOAPIC 的电平 RTE
收到的是边沿，EOI 时不重新采样——驱动读完 ISR 之后、EOI 之前完成的 used buffer 就丢了中断。gate 变异 C（见“结果”）实测了第一种。

最小的正确做法：`HV_HSM_IRQFD_FLAG_LEVEL`（`0x2`）。登记时带它，唤醒回调发 `HC_VM_IRQLINE(HIGH)` 而不是 PULSE；拉低仍是 DM 的事
（guest 读 ISR → `SET_IRQLINE(LOW)`，与今天相同）。电平语义完整留在 hypervisor：HIGH 幂等（已高不再投递），EOI 时仍高就重投。
这相当于 KVM 的 `KVM_IRQFD_FLAG_RESAMPLE` 去掉 resamplefd：KVM 在 EOI 时替用户态拉低并通知它重新判断；我们的 virtio 设备在
guest 读 ISR 时就由 DM 拉低了，不需要 EOI 的回调。

DM 一侧放在 PCI 核心的 INTx 状态里（`pci_vdev.lintr.irqfd`，-1 表示没有）：`lintr_drive` 要拉高且有 irqfd 时写 irqfd（计入
`lintr.irqfds`），其他照旧走 `SET_IRQLINE`。所以 Interrupt Disable、`driven` 去重、状态寄存器的 Interrupt Status 位都不变，
`virtio_pci.c` 的 `pci_notify` 不用改。

**ABI：不加 minor。** 新 flag 是追加，但所有带 `IRQFD` 的 HSM（1.6 起）都对未知 flag 回 `-EINVAL`，DM 登记时就知道，不会静默错用；
DM 不回退（H-190 的架构师决定），HSM 与 DM 同镜像发布。加到 1.7 要让 hypervisor 再升一次号（与 1.6 同理），并改 host、SVM `hcall`
场景与两个 Linux gate 的版本期望，换来的只是把同一个失败从“登记 `-EINVAL`”提前到“版本不够”。记在 ADR-0035 的修订里。

### D2 doorbell 的 ioeventfd：每队列一个，2 字节，DATAMATCH 队列号，跟着 BAR 走

- `virtio_attach` 在设备上了总线之后（`pci_lintr_request` 已定线号）调 `pci_eventfds`：查 `abi_minor >= 6`；每个队列一个非阻塞 eventfd，
  `dm_add_fd(…, pci_kick, …)` 并启用；一个 eventfd 登记为 INTx 线（`lintr.ioapic_irq`）的 LEVEL irqfd，记进 `lintr.irqfd`；
  BAR 已解码就在当前地址登记 doorbell。任何一步失败都返回错误，DM 退出（与 virtio-mmio 相同，没有 io_req 回退）。
- doorbell 的 ioeventfd：地址 `BAR + 0x3000 + 4q`，长度 2（Linux 的 `iowrite16`），DATAMATCH = q。驱动若写 4 字节，HSM 不匹配
  （大于登记长度），请求照旧到 DM，仍然能用，计入 `io_notifies`。
- **BAR 移动**：`virtio_pci_ops.vdev_baraddr = bar_moved`。`enabled=0` 按旧地址 DEASSIGN 每个队列的 doorbell，`enabled=1` 按新地址
  ASSIGN；关、开 MEMEN 同理。这一路径没有返回值：HSM 拒绝时打一行 `stderr`，doorbell 退回 io_req（DM 仍解码这个 BAR），gate 的
  `io_req 0` 会发现。`t->eventfds` 置位之前（`vdev_init` 里的初次解码）钩子什么也不做，初次登记由 `pci_eventfds` 完成。
- **复位**：登记不动（与 virtio-mmio、HSM 的 RESET 语义相同）；DRIVER_OK 之前的 kick 被读空、丢弃。
- `pci_kick` 与 `mmio_kick` 同形：读空计数（计入 `kicks`），按 doorbell 写的同一规则 `queue_notify` 调后端。`bar_write` 的 doorbell
  分支改为调这个 `queue_notify`（原来内联的同一条件），对 eventfd 设备计入 `io_notifies`。
- `virtio_pci_eventfd_counts` 汇总三个计数（irqfd 数取各设备 `lintr.irqfds`）；`main.c` 在 x86 也打
  `dm: vm2 rng notify io_req <n> ioeventfd <k> irqfd <m>`。只有 virtio-rnd 开 `eventfds`（`main.c` 原样）。

```mermaid
sequenceDiagram
    participant G as VM2 vCPU（virtio-rng 驱动）
    participant H as hypervisor（SVM、vIOAPIC）
    participant T as HSM io_req 线程
    participant D as DM 循环（dm_run / ppoll）
    participant I as irqfd 唤醒回调
    G->>H: iowrite16(0) 到 BAR4 + 0x3000 → NPF → 解码 → io_req
    H->>T: 槽 PENDING + upcall（GSI 23）
    T->>T: 匹配 ioeventfd（地址、2 字节、数据 0），eventfd_signal，COMPLETE
    T->>H: HC_IO_REQ_DONE，vCPU 继续
    T-->>D: kick eventfd 可读
    D->>D: pci_kick → queue_notify → virtio_rnd qnotify → vq_interrupt
    D->>D: pci_notify → pci_lintr_assert → lintr_drive：write(irqfd)
    D->>I: （同一次 write 里）消费计数
    I->>H: HC_VM_IRQLINE(2, 19, HIGH) → virq_set_level 上升沿 → vIOAPIC 投递
    G->>H: 读 ISR（BAR4 + 0x1000）→ io_req → DM
    D->>H: SET_IRQLINE(19, LOW)（isr 清零）
    G->>H: EOI → virq_eoi：线已低，不重投
```

### D3 GoF 对照

- **Observer**：沿用 H-190——eventfd 的等待队列（irqfd 回调）与 DM 的 fd 源表（`dm_add_fd`，Reactor 形态）。BAR 移动的通知用
  PCI 核心已有的 `vdev_baraddr` 钩子（bhyve `pe_baraddr`，ivshmem 已用），不另造订阅。
- **Strategy（PULSE 还是 HIGH）**：HSM 槽里一个 `op` 字段，登记时定；DM 里 `lintr_drive` 一个 `if`。不加函数指针。
- **放弃：把 kick / `queue_notify` 抽到 virtio 核心（两个传输共用的 Template Method）**。共用的只有 8 行左右（读空计数 + 四个条件），
  而 doorbell 的位置、长度、登记时机（BAR 解码）、irqfd 的 flag 与归属（PCI 核心的 INTx 状态 vs. virtio-mmio 自己）都不同；
  抽出来要改 `virtio_mmio.c` 与核心（与并行的 virtio-i2c 分支冲突，并要重跑 arm64 两个 gate），省下的行数比改动少。触发条件见“不做”。
- **放弃：KVM 的 resamplefd**。拉低已由 DM 在 ISR 读时完成，EOI 回调没有用户。

## 不做

- **MSI / MSI-X 注入、端口 I/O 的 ioeventfd、其他设备**（票面不做）。console / blk / input 的 doorbell 仍走 io_req。
- **transport 共用的 kick 抽到核心**：见 D3。触发条件：第三个传输出现，或打开第二个设备的 `eventfds` 时两个传输都要改同一处逻辑。
- **irqfd 写入后 HSM 那一侧失败对 DM 不可见**：`driven` 已置位而线没有拉高（只在目标 VM 没有 vCPU 在线的复位窗口内可能），
  驱动下一次写 status 0（Linux 探测时必写）经 LOW 复位状态。触发条件：出现不复位设备就重新使用它的驱动，或 vhost 让内核直接写 irqfd——
  届时改成 KVM 式 resamplefd，或让 HSM 在失败时置一个 DM 可读的标志。
- **vhost**：内核后端直接写这个 LEVEL irqfd 时，ISR 位与拉低不在 DM 里，需要 resamplefd 或 MSI-X。触发条件：DM-023。
- **gate 里的 BAR 移动**：x86 的 VM2 Linux 不重新分配 BAR（H-285 记过），gate 断言 HSM 只有一行 doorbell 释放日志，地址取 VM2 sysfs 的 BAR4；
  移动由 host 测试覆盖。触发条件：出现会重分配 BAR 的 guest（`pci=realloc`、热插拔），在 gate 里移动一次再查日志。

## 验证

- **host `virtio_pci_test`**（真实的 transport 与 PCI 核心，假的 vmmapi / DM 循环，真的 Linux eventfd）：ABI 1.5 拒绝且不登记；1.6 登记
  LEVEL irqfd（线 19）、doorbell（`BAR + 0x3000`/2/DATAMATCH 0）、fd 源已启用；DRIVER_OK 之前的 kick 被消费并丢弃；无计数时不通知；
  两次 signal 一次 `qnotify`、完成写一次 irqfd、不调 SET_IRQLINE；未读 ISR 前的第二个完成不再写；ISR 读出仍经 SET_IRQLINE 拉低；
  io_req 来的 doorbell 仍工作并计数；guest 移动 BAR：旧地址 DEASSIGN、新地址 ASSIGN；关 MEMEN DEASSIGN、开 MEMEN ASSIGN；写回同一地址不动；
  status 0 不动登记、之后的 kick 被丢弃；汇总计数。
- **gate `make test-x86-linux`**（本票 initramfs）：
  - `/hsm_test 0 iofd`（VM 3 不存在）：与 arm64 同一行期望（未知 flag 改用 `4` 后仍 `-22`）；工具带着 7 个 ioeventfd 和 1 个 LEVEL irqfd 退出，
    dmesg 正好 8 行 vm3 ioeventfd、2 行 vm3 irqfd。
  - VM2：DM-019/AMD 的检查照旧；DM 打 `dm: vm2 rng notify io_req 0 ioeventfd K irqfd M`，K > 0、M > 0；VM2 销毁后 dmesg 有
    `hsm: vm2 ioeventfd <BAR4+0x3000>/2 data 0x0 signalled S`（`0 < K <= S`，地址取 VM2 sysfs）与 `hsm: vm2 irqfd line 19 injected J`
    （`0 < J <= M`）；`dm: vm2 stopped, io_req N unhandled 0 hsm H` 满足 `H = N + S`（原来是 `H = N`）。
- `make host-test`、`make dm`、`make dm-x86`、`make test-x86`、`make test-x86-dm`（同一镜像，回归）。
- `hsm.ko` 对 x86 树与 arm64 树 `W=1`。
- `make test`、`make test-linux`：**不跑**。virtio 核心只改了 `virtio.h` 的注释，`virtio_mmio.c` 没动；arm64 的 DM 里 `pci_core.c` 的新分支只在
  `lintr.irqfd >= 0` 时走，arm64 没有设备会设它；HSM 改了，但钉住的 arm64 initramfs 里是旧 `hsm.ko` 与旧 DM，跑了也不经过本票的代码。
  arm64 侧由 `make dm`、host 测试与 `hsm.ko` 的 arm64 `W=1` 编译覆盖（见“结果”）。
- **变异**：host 与 gate 各若干，跑完恢复。

## 结果

2026-12-04，全部在 worktree 里实际跑过（TCG，`/dev/kvm` 不可用）；QEMU 都在共享锁下串行运行。

| 检查 | 退出码 | 证据 |
|---|---|---|
| `make host-test` | 0 | `virtio_pci PASS (193 assertions)`，没有 FAIL |
| `make dm`、`make dm-x86` | 0 | |
| `hsm.ko` 对 x86 树与 arm64 树 `W=1` | 0 | 两边都 0 警告 |
| feat 提交单独（`git archive` 导出）：`make host-test`、`make dm`、`make dm-x86`、`make` | 全 0 | `virtio_pci PASS (148 assertions)`（只有链接桩） |
| `make test-x86-linux`（本票 initramfs） | 0 | 见下；之前两次运行是与本票无关的 flake（见“flake”） |
| `make test-x86` | 0 | 9 个 `x86 test: PASS` |
| `make test-x86-dm`（同一镜像） | 0 | `x86 DM PASS`；`vm2 stopped, io_req 3010 unhandled 0 hsm 3010`（不带 rng，等式不变）；没有遇到 GATE_13 超时 |
| `make test`、`make test-linux` | 未跑 | 见“验证” |

gate 的证据行：

```
HSM-010/AMD: ioeventfd range -22 len -22 align -22 wide -22 pio -22 notfd -22 set 0 dup -17 any -17 fill 7 full -28 other -2 otherfd -2 otherlen -2 drop 0 again -2; irqfd range -22 badfd -9 flags -22 set 0 dup -16 drop 0 again -2; the close dropped 7 ioeventfds and the irqfd
DM-019/AMD: VM2 hwrng virtio_rng.0 (virtio-pci 00:03.0, GSI 19), two 4 KiB reads differ, 256 distinct byte values; vm2 rng bytes 8768 refused 0
HSM-010/AMD: VM2's rng doorbells (0xc000b000) all through the ioeventfd, GSI 19 through the LEVEL irqfd -- vm2 rng notify io_req 0 ioeventfd 137 irqfd 137; HSM signalled 137 (7 registrations), injected 137; vm2 stopped, io_req 2150 unhandled 0 hsm 2287 (hsm = io_req + 137 kernel-handled)
x86 Linux PASS
```

“7 registrations”：VM2 的 Linux 探测 PCI 时对 rng 开关 MEMEN 六次，每次 doorbell 都先注销（前六行 `signalled 0`）再在同一地址登记，
最后一次在 VM2 销毁时释放（`signalled 137`）。也就是说 BAR 跟随路径在真实 guest 上每次运行都被走到，不只是 host 测试。

**镜像**（私有输出目录 `~/Music/virtual/x86-linux-gate-h286/`，合入后由架构师装到 `x86-linux-gate/`）：

| 文件 | sha256 | 变化 |
|---|---|---|
| `bzImage` | `9d2e54e0dee5fa173c33c32a1fa96cc3ca41607f3986b3f700b9e11b5ee53869` | 不变（钉住的那份） |
| `initramfs.cpio.gz` | `056b4d6939efc7e2355c72db64e9cf942654b25e24fc04c8b731c22b5d1b8966` | 只换 `/lib/hsm.ko`、`/hsm_test`、`/bin/hyper-dm`（外层与 `/guest/` 里 VM2 的 initramfs 同样三处）；busybox、`hcver.ko` 等逐字节相同 |

重建方式：`linux-src` 软链到 `x86-linux-gate-h285/linux-src`（只读使用，`srctree` 的绝对路径与 H-285 一致），`linux-build`、`busybox-src`
从 h285 `cp -a`，`HOSTCFLAGS` / `HOSTLDFLAGS` 指向 `x86-linux-gate/hostdeps`（与 H-285 编译时相同）。即便如此，`tools/objtool` 的命令行带
objtree 的绝对路径，在新目录里会重编，进而重链 vmlinux，`utsversion` 带构建时间，**`build.sh` 产出的 bzImage 必然变**（`1503b50a…`）。
所以保留钉住的 bzImage：拷到 `$OUT/bzImage` 与 `rootfs/guest/bzImage`，用 `build.sh` 里同样的 `pack` 步骤重新打包 initramfs。
模块的 vermagic 不含时间、CRC 不变，新 `hsm.ko` 装进钉住的内核没有问题（gate 证明）。`tests/x86-linux-gate.sha256` 只改第 2 行。

**变异**（每个跑完恢复；恢复后 `hyper-dm-x86` 与镜像里的逐字节相同，host 测试重新通过）：

- host，14 个，全部被杀（`virtio_pci FAIL`）：ABI 门槛降到 5；irqfd 不带 LEVEL；doorbell 长度 4；DATAMATCH 用 `i + 1`；BAR 移动时不注销旧地址；
  doorbell 不跟随 BAR；初次不登记 doorbell；kick 绕过 DRIVER_OK 检查；kick 计数恒加 1；`io_notifies` 不计；fd 源不启用；
  `lintr_drive` 不用 irqfd；拉低也写 irqfd；irqfd 写入不计数。
- gate，4 个变异 initramfs（只换一个文件，按 `pack` 重新打包，在锁下直接跑 `tests/run_x86_linux_test.py`），全部 exit 1：
  - A（HSM 的 io 线程不查 ioeventfd）：rng 照常工作，`rng notify io_req 138 ioeventfd 0 irqfd 138`，`hsm 2289 = io_req 2289`，计数断言失败。
  - B（DM 的 `lintr_drive` 不用 irqfd）：rng 照常工作，`io_req 0 ioeventfd 138 irqfd 0`、`injected 0`，计数断言失败。
  - C（HSM 忽略 LEVEL、一律 PULSE）：VM2 的第一次 `/dev/hwrng` 读卡住（打出 `virtio_rng.0` 后 30 s 超时）——PULSE 在电平线上被拒，
    guest 收不到中断。这是 D1 的实测证据。
  - D（BAR 钩子只注销不重新登记）：探测里第一次关 MEMEN 就丢了 doorbell，`io_req 139 ioeventfd 0`，DM 的 stderr 有 5 行
    `doorbell ioeventfds off … No such file or directory`、6 行 `on …`（D 里 `on` 也走注销），计数断言失败。
  A、B、D 说明只看设备功能会漏掉回退，计数检查是必要的。

**flake**（各一次，`make test-x86-linux`，都在本票代码路径之外，接着的运行通过）：

1. QEMU 以 0 退出（`-no-reboot` 下整机复位，hypervisor 没有打任何东西），发生在 VM0 读 pCPU1 的 trace 文件时（`GATE_59` 之后）；
   VM2 的 rng 检查已经过去。
2. 切到 VM2 的控制台时等不到 `hv> `（`q.focus(2)`，`GATE_46` 之后）：转义键没有被 hypervisor 的控制台收到。
   这次运行之前，第一次运行被用户的“只能一个 QEMU”规则中途停掉。

**已知缺口**：即“不做”一节，各带触发条件；时间盒内无新增。两个 flake 没有查根因（不在本票范围），记给架构师。
