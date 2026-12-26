# HSM-010：ioeventfd 与 irqfd

**状态**：实现完成，gate 与变异结果见“结果”，待关卡②（架构师）。
**Linear**：H-190（HSM-010）。
**架构覆盖**：通用。HSM 部分（`hsm_eventfd.c`）与架构无关，arm64 与 x86 都编过；DM 只在 virtio-mmio（arm64）上接了，
arm64 的 Linux gate 跑全链路；x86 只编（`make dm-x86`、`hsm.ko` 对 x86 树），virtio-pci 的接线与 x86 gate 是 AMD 后续（见“不做”）。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。
**风险**：R2（HSM 的 io_req 线程、eventfd 唤醒回调里的并发与资源生命周期；hypervisor 只改 ABI minor 一个常量）。

## 现状（`git grep` 核实）

- **io_req 的分发**（`guest/hsm/hsm_main.c`）：upcall 中断 `hsm_upcall_isr` 只置 `kick` 并唤醒 `hsm_io_thread`；线程扫 16 个槽，
  PENDING 的写成 PROCESSING，DM 模式下置 `ready` 位、唤醒 `IO_REQ_WAIT`，DM 用 `IO_REQ_COMPLETE` 交回，线程再发
  `HC_IO_REQ_DONE`（`done_pending[]`，只有 HC_OK 才清）。内核模式（测试用的 `IO_REQ_START`）在线程里 `hsm_io_handle` 直接完成。
  STOP 时 `hsm_io_outstanding()` 看 `ready`、`in_dm`、`done_pending`。槽里的 `kernel_handled`（偏移 132）有 `_Static_assert`，
  hypervisor 发请求时清零（`io_req.c`），没人置它。
- **中断线**：`HV_HSM_IOCTL_SET_IRQLINE` → `HC_VM_IRQLINE(vmid, virq, op)` → `hc_vm_irqline` → `virq_pulse` / `virq_set_level`
  （ADR-0033 的通用 virq 核心，线号是目标 VM 自己的，不是平台中断号）。DM 的 `mmio_notify` 每次完成都 `vm_set_gsi_irq(PULSE)`。
- **DM 的通知路径**（`devicemodel/hw/virtio_mmio.c`）：guest 写 QueueNotify（窗口偏移 `0x50`）→ 陷入 → io_req → HSM → DM 的
  `dm_run`（单线程 `ppoll`：HSM fd、事件 eventfd、最多 4 个设备 fd 源 `dm_add_fd`）→ `emulate_mem` → `reg_write` → 后端 `qnotify`。
  virtio-rnd（DM-019，`third_party/acrn/devicemodel/virtio_rnd.c`）在 `qnotify` 里同步填满整条链，gate 里在线 100、`0x0b000600`。
- **HSM 已有的 eventfd 用法**：DM-003 的生命线事件（`SETUP_VM_EVENT_FD`），每 VM 一个、归登记它的 file、close 时释放；
  `hsm_event_release(file)` 的模式（file 为 NULL 表示全部）。
- **ABI**：hypervisor `HC_VERSION` 是 1.5，HSM 的 `HV_HSM_ABI_MINOR` 是 5，报告 min(两者)。ADR-0035 规则 1：新 ioctl 加 minor。
- **ACRN 参照**（Linux `drivers/virt/acrn/ioeventfd.c`、`irqfd.c`，`include/uapi/linux/acrn.h`）：`struct acrn_ioeventfd {fd, flags, addr, len, reserved, data}`，
  flags `PIO 0x1`、`DATAMATCH 0x2`、`DEASSIGN 0x4`；长度 1/2/4/8；冲突 = 同 eventfd、同地址、任一方 wildcard 或数据相同（`-EEXIST`）；
  匹配 = 同类型、同地址、`length >= len`、wildcard 或数据相同；写匹配就 `eventfd_signal`，读回 0。irqfd：`{fd, flags, msi}`，
  唤醒回调里直接 `acrn_msi_inject`（hypercall），POLLHUP 排一个 shutdown work；同一 eventfd 重复 `-EBUSY`；
  VM 销毁时 `acrn_ioeventfd_deinit` / `acrn_irqfd_deinit`。ACRN 的 irqfd 先加进链表、在锁外 `vfs_poll` 挂唤醒，与 deassign 有窗口。

## 决定

### uapi（`hsm_uapi.h`，ABI 1.6）

```c
struct hv_hsm_ioeventfd { unsigned int vmid; int fd; unsigned int flags; unsigned int len;
                          unsigned long long addr, data; };          /* 32 字节，无填充 */
#define HV_HSM_IOEVENTFD_FLAG_DATAMATCH 0x2U
#define HV_HSM_IOEVENTFD_FLAG_DEASSIGN  0x4U
#define HV_HSM_IOCTL_IOEVENTFD _IOW('H', 24, struct hv_hsm_ioeventfd)
struct hv_hsm_irqfd { unsigned int vmid; int fd; unsigned int flags; unsigned int virq; };
#define HV_HSM_IRQFD_FLAG_DEASSIGN 0x1U
#define HV_HSM_IOCTL_IRQFD     _IOW('H', 25, struct hv_hsm_irqfd)
```

ACRN 的 ioctl 是每 VM 一个 fd，这里是一个设备 fd，所以结构体带 `vmid`；flag 值照 ACRN。irqfd 用**线号**（`virq`，与 SET_IRQLINE 同义），
不用 ACRN 的 MSI 地址/数据：注入走已有的 `HC_VM_IRQLINE` → `virq_pulse`，不写死 SPI。

### 语义（照 ACRN，能用的都用）

- **ioeventfd**：VM `vmid` 的 guest 对 `addr` 的 MMIO **写**，大小 ≤ `len`，带 DATAMATCH 时值等于 `data`——HSM 在 io_req 线程里
  `eventfd_signal`，把槽写成 COMPLETE（并置 `kernel_handled = 1`，ACRN 的提示字段），DONE 照常由线程发；DM 看不到这个请求。
  不匹配的（读、别的地址、别的值、端口 I/O）照旧交给 DM（或内核测试模式）。匹配规则、冲突规则抽成纯函数 `guest/hsm/hsm_ioeventfd.h`，
  内核与 host 测试共用。
- **irqfd**：eventfd 每被 signal 一次，唤醒回调就 `eventfd_ctx_do_read` 消费计数（KVM 的做法，计数不会涨满）并
  `HC_VM_IRQLINE(vmid, virq, PULSE)` 一次——ACRN 的“一次 signal 注入一个 MSI”在线号模型里就是一个脉冲（边沿）。hypercall 失败
  （VM 不存在、没有 vCPU 在线、线号非法）只是不计数（2026-12-26 补：目标正在 reset / destroy 时也回 ENODEV；以前检查与投递之间不持锁，拆除落在中间会让新 Guest 启动时线仍是高的，见[hypercall 随机测试](2026-12-26-hypercall-fuzz.md)）。登记时已经积着的计数不注入（DM 登记的是新建的 eventfd）。
- **都不要求 VM 已存在**：HSM 不保存 VM 对象（ADR-0037）；DM 在 CREATE 之前就登记（设备初始化在 `launch_boot` 之前），
  VM 不存在时 ioeventfd 永远不匹配（没有请求），irqfd 的 hypercall 回 ENODEV。

### 用户输入全部在 HSM 里校验（DM 比内核更不可信）

| 检查 | 结果 |
|---|---|
| `vmid >= 8`（与 HSM 其他每 VM 表一致） | `-EINVAL` |
| ioeventfd：flags 只能是 DATAMATCH / DEASSIGN（ACRN 的 PIO 也拒绝）；`len` 只能 1/2/4/8；`addr` 按 `len` 对齐（对齐也保证 `addr + len` 不回绕）；DATAMATCH 时 `data` 必须装得进 `len` 字节 | `-EINVAL` |
| `fd` 不是 eventfd / 不是打开的 fd | `-EINVAL` / `-EBADF`（`eventfd_ctx_fdget` / `eventfd_fget` 的返回） |
| ioeventfd 重复：同 VM、同地址，任一方不带 DATAMATCH 或数据相同——**不论是不是同一个 eventfd**（比 ACRN 严：另一个 eventfd 在同一位置永远不会被 signal） | `-EEXIST` |
| irqfd 重复：同 VM 同一个 eventfd | `-EBUSY`（ACRN 的值） |
| 每 VM 每种 8 个 | `-ENOSPC` |
| DEASSIGN：必须由登记它的 file、用同一个 eventfd、同地址/长度/数据方式（irqfd：同 VM、同 eventfd、同 file） | 否则 `-ENOENT` |
| irqfd 的未知 flag | `-EINVAL` |

`virq` 不在 HSM 里校验：HSM 不知道目标 VM 的线数，hypervisor 每次调用都校验（`VIRQ_MAX`、线的归属与触发方式），与 SET_IRQLINE 相同。

### 释放与竞争

登记是每 VM 8 个的静态槽（不分配内存），归登记它的 `struct file`。释放的四条路径：DEASSIGN、该 file 的 `release`（DM 退出或崩溃）、
VM 的 **DESTROY 成功之后**（无论谁登记的；RESET 不释放，guest 重启后 DM 的设备还要用）、模块卸载（届时所有 file 都已关，只是兜底）。
释放时 `pr_info` 一行带计数：`hsm: vm<N> ioeventfd 0x<addr>/<len> data 0x<d>|any signalled <n>`、`hsm: vm<N> irqfd line <virq> injected <n>`——
这就是 gate 要的“HSM 的内核处理计数”。

- **ioeventfd 的 signal 与 deassign / DESTROY**：两张表共用 `fd_lock`（mutex）。io_req 线程在锁内匹配、`eventfd_signal`、计数；
  释放路径在锁内摘掉槽，锁内 `eventfd_ctx_put`。所以线程不可能对一个已经 put 的 ctx 发 signal。锁序：DESTROY 持
  `consumer.lock` → `mem_lock` → `fd_lock`；线程只拿 `fd_lock`；`hsm_release` 在拿 `consumer.lock` 之前释放 eventfd 登记——
  没有反向的锁序。STOP 在 `consumer.lock` 下 `kthread_stop`，而持 `fd_lock` 的人（配置 ioctl、release、DESTROY）都不会等
  `consumer.lock` 之外的东西去等线程：DESTROY 与 STOP 都要 `consumer.lock`，互斥。
- **irqfd 的唤醒与 deassign / DESTROY**：唤醒回调在 eventfd 的等待队列锁里运行（关中断），只碰自己的槽；释放路径先
  `eventfd_ctx_remove_wait_queue`（拿同一把锁）摘掉回调——它返回后没有回调在跑、也不会再有——然后才打日志、`eventfd_ctx_put`、
  清槽。挂回调（`vfs_poll`）和摘回调都在 `fd_lock` 内，所以不会出现 ACRN 那种“已入表、还没挂上回调时被 deassign”。
  **不要 POLLHUP 的 shutdown work**（ACRN、KVM 有）：槽自己持有 ctx 引用，DM 关掉 eventfd 只会留下一个闲置的槽，等 deassign、
  close 或 DESTROY 时释放；也就没有 work item 与释放路径之间的竞争。
- **剩下的窄窗口**：DESTROY 的 hypercall 成功到 `hsm_fds_release` 之间，若别的 file 抢先 CREATE 了同一个 vmid，而旧 irqfd 恰好被
  signal，新实例会收到一个多余的边沿中断。CREATE 不拿 `consumer.lock`，不与 DESTROY 串行。登记 irqfd 的 DM 就是做 DESTROY 的 DM，
  它在 DESTROY 返回前不会再 signal，所以实际上不会发生；记下，不加锁。
- **io_req 与 STOP**：被 ioeventfd 完成的槽与内核模式一样，线程自己置 `done_pending`；STOP 已有的“停线程后再查一次 outstanding，
  有就重启线程”覆盖这个窗口，不用新逻辑。HSM 的 `handled`（STOP 返回、DM 打印成 `hsm N`）因此包含内核完成的请求：
  `hsm = DM 的 io_req + ioeventfd signalled`，gate 断言这个等式。

### ABI 1.6（ADR-0035 规则 1）

新 ioctl 加 minor。HSM 报告 min(hypervisor, 自己)，所以只升 HSM 的话 DM 看到的仍是 1.5，无法按规则 1 判断。**决定：hypervisor 的
`HC_VERSION_MINOR` 也升到 6，没有新调用**（与 1.4 只有 hypervisor 有新东西、HSM 不接对称）。DM 在 `abi_minor < 6` 时拒绝把设备放到
eventfd 上（`-ENOSYS`），不回退到 io_req——HSM 和 DM 同镜像发布（架构师决定：不做回退）。期望跟着改：host `hypercall_test`、
SVM `hcall` 场景（`== 6`、`version 1.6` 两行）、arm64 Linux gate 7 处 `1.5` → `1.6`。x86 的两个 gate 跑钉住的旧 `hsm.ko`（报告 1.3），不变。

### DM：virtio-rnd 的通知与完成走 eventfd

- `struct virtio_where` 加 `eventfds`；arm64 的 `virtio_attach` 看到它就在登记 MMIO 窗口后调 `mmio_eventfds`：每个队列一个非阻塞 eventfd，
  登记 ioeventfd（`ipa + 0x50`，长度 4，DATAMATCH = 队列号），加进 DM 循环的 fd 源（`dm_add_fd`，回调 `mmio_kick`）；再一个 eventfd
  登记为本设备线（`t->irq`）的 irqfd。任何一步失败都返回错误，DM 退出（close 时 HSM 释放已登记的）。
- `mmio_kick`：读空 eventfd（计数记入 `kicks`），然后按 QueueNotify 寄存器写的同一规则（抽成 `queue_notify`：DRIVER_OK、队列存在且已启用）
  调后端 `qnotify`。DM 依旧单线程：回调在 `dm_run` 的 `ppoll` 循环里跑，virtio 状态不需要加锁。
- `mmio_notify`：设备在 eventfd 上时写 irqfd（计入 `irqfds`），否则照旧 SET_IRQLINE。到达 `reg_write` 的 QueueNotify 对这类设备计入
  `io_notifies`（应当是 0）。
- 只给 virtio-rnd 开（`main.c` 设 `w.eventfds = 1`；virtio-pci 忽略这个字段）。退出时 arm64 多打一行
  `dm: vm2 rng notify io_req <n> ioeventfd <k> irqfd <m>`。

```mermaid
sequenceDiagram
    participant G as VM2 vCPU（virtio-rng 驱动）
    participant H as hypervisor
    participant T as HSM io_req 线程
    participant E as kick eventfd
    participant D as DM 循环（dm_run / ppoll）
    participant I as irqfd 唤醒回调
    G->>H: 写 QueueNotify（0x0b000650，4 字节，值 0）→ 陷入
    H->>T: io_req 槽 PENDING + upcall
    T->>T: PROCESSING；fd_lock 下匹配 ioeventfd（地址、长度、数据）
    T->>E: eventfd_signal；signalled++
    T->>T: kernel_handled = 1，COMPLETE，done_pending
    T->>H: HC_IO_REQ_DONE
    H->>G: vCPU 继续（不等 DM）
    E-->>D: 可读
    D->>D: mmio_kick：读空计数，queue_notify → virtio_rnd qnotify（填链，used）
    D->>I: vq_interrupt → mmio_notify：write(irqfd, 1)
    I->>I: 等待队列锁内：消费计数
    I->>H: HC_VM_IRQLINE(2, 100, PULSE) → virq_pulse
    H->>G: 线 100 的边沿中断；injected++
```

### GoF 对照

- **Observer**：eventfd 的唤醒就是 Linux 的等待队列——`init_waitqueue_func_entry` 挂一个回调，`eventfd_signal` 通知所有订阅者。
  irqfd 直接用它（与 ACRN、KVM 一样），没有自己的订阅表；ioeventfd 一侧 HSM 是发布者，订阅者是 DM 的 `ppoll`。不另造抽象。
- **Chain of Responsibility（io_req 的处理者链）**：ACRN 用 ioreq client 列表按地址范围分派（ioeventfd 是一个非默认 client）。这里只有
  两个处理者（ioeventfd、DM/内核测试），在线程里一个 `if` 就够，**放弃**引入 client 链；第三个内核处理者出现时再抽（见“不做”）。
- **Strategy（mmio_notify 选 SET_IRQLINE 还是 irqfd）**：一个 `if`，不加函数指针。DM 的 fd 源表（`dm_add_fd`）本身就是已有的
  Observer/Reactor 形态，复用它而不是另开线程。

## 不做

- **vhost 后端**（DM-023）。
- **端口 I/O 的 ioeventfd**（ACRN 的 `PIO` 标志）：拒绝。触发条件：x86 的 virtio-pci 用端口通知（legacy）或做 vhost 时，加 `type` 匹配
  （纯函数里一个字段）与 host 用例。
- **virtio-pci（x86）的接线与 x86 Linux gate**：AMD 后续。`virtio_pci.c` 忽略 `eventfds`（`ponytail:` 注释在 `virtio.h`）。触发条件：
  AMD 的 HSM-010 子票——按 notify BAR 的地址登记 ioeventfd、INTx 线登记 irqfd，重建 x86 镜像时期望改 1.6。
- **其他 virtio 设备上 eventfd**：只有 rnd 用。console / blk / net 的通知仍走 io_req。触发条件：要量化或要 vhost 时逐个打开
  `w.eventfds`（net 的两个队列加 tap 正好占满 4 个 fd 源，届时把 `DM_FD_SOURCES` 加大）。
- **POLLHUP 自动拆除**：见“释放与竞争”。触发条件：出现长期运行、反复开关 eventfd 而不 deassign 的用户，8 个槽不够用。
- **ioreq client 链**：见 GoF。触发条件：第三个内核里的 io_req 处理者。
- **irqfd 登记时注入已积压的计数**（ACRN 会注入一次）：不做，DM 登记新 eventfd。

## 验证

- **host `hsm_ioeventfd_test`**（编译真实的 `hsm_ioeventfd.h`）：长度 0/1/2/3/4/8/16；各长度的对齐；顶端地址；flags（PIO、未知位、
  DATAMATCH|DEASSIGN）；1/2/4/8 字节的 data 上限；冲突（同数据、不同数据、wildcard 两侧、不同地址、不同长度）；匹配（更短的写、
  更长的写、错值、邻近地址、地址在范围内但不是起点、wildcard）。
- **host `virtio_mmio_test`**（真实的 transport，假的 vmmapi / DM 循环，真的 Linux eventfd）：ABI 1.5 拒绝且不登记；1.6 登记的 ioeventfd 是
  `ipa + 0x50`/4/DATAMATCH 0、irqfd 是设备线、fd 源已启用；DRIVER_OK 之前的 kick 被消费并丢弃；无计数时不通知；两次 signal 一次
  `qnotify`、完成写一次 irqfd、不调 SET_IRQLINE；寄存器写的 QueueNotify 仍工作并计入 `io_notifies`；汇总计数。
  其余链接 `virtio_mmio.c` 的 host 测试加了不会被调用的桩。
- **gate `make test-linux`**（新 initramfs）：
  - `hsm_test 0 iofd`（VM 3 不存在，什么都不会触发）：ioeventfd 的 range/len/align/wide/pio/notfd 都 `-22`，登记 0，同址同数据（另一个 file）
    `-17`，wildcard `-17`，再登记 7 个（共 8）后第 9 个 `-28`，别的 file / 别的 eventfd / 别的长度 deassign `-2`，自己的 0，再一次 `-2`；
    irqfd 的 range `-22`、坏 fd `-9`、未知 flag `-22`、登记 0、重复 `-16`、deassign 0、再一次 `-2`。工具带着 7 个 ioeventfd 和 1 个 irqfd 退出，
    dmesg 里正好 8 行 vm3 ioeventfd、2 行 vm3 irqfd（手动 deassign 的加 close 释放的）。
  - VM2：DM-019 的检查照旧通过（hwrng 两次 4 KiB 不同、≥200 种字节、virtio3 中断计数 > 0）；DM 打
    `dm: vm2 rng notify io_req 0 ioeventfd K irqfd M`，K > 0、M > 0；VM2 销毁后 dmesg 有
    `hsm: vm2 ioeventfd 0xb000650/4 data 0x0 signalled S`（`0 < K <= S`）与 `hsm: vm2 irqfd line 100 injected J`（`0 < J <= M`）；
    `dm: vm2 stopped, io_req N unhandled 1 hsm H` 满足 `H = N + S`。
  - 最后的 `rmmod hsm` / `insmod` 照旧干净（HSM-011 的检查）：卸载时没有残留的登记（都已随 file 关闭释放）。
- **`make test`**：回归，含 SVM `hcall` 的 1.6。
- **x86 编译**：`hsm.ko` 对钉住的 x86 树 `W=1` 0 警告；`make dm-x86`。
- **变异**：新检查各一次，跑完恢复。

## 结果

2026-12-03，全部在 worktree 里实际跑过：

| 检查 | 退出码 | 证据 |
|---|---|---|
| `make host-test` | 0 | `hsm_ioeventfd PASS (39 assertions)`、`virtio_mmio PASS (168 assertions)`、`hypercall PASS (265 assertions)`，0 个 FAIL |
| `make test` | 0 | `ALL PASS`；pause-fault 的 `FAIL: service reported quiescence FAIL` 是该场景故意的输出 |
| `make test-linux LINUX_INITRD=build/gate/initramfs.cpio.gz` | 0 | 见下 |
| `make dm-x86` | 0 | `build/dm/hyper-dm-x86` |
| `hsm.ko` 对 x86 树 `W=1` | 0 | 0 警告 |
| feat 提交单独（`git checkout-index` 导出）：`make host-test`、`make dm`、`make dm-x86`、`make` | 全 0 | |

Linux gate 的证据行：

```
HSM-010: ioeventfd range -22 len -22 align -22 wide -22 pio -22 notfd -22 set 0 dup -17 any -17 fill 7 full -28 other -2 otherfd -2 otherlen -2 drop 0 again -2; irqfd range -22 badfd -9 flags -22 set 0 dup -16 drop 0 again -2; the close dropped 7 ioeventfds and the irqfd
HSM-010: VM2's rng notifies all through the ioeventfd, completions through the irqfd -- vm2 rng notify io_req 0 ioeventfd 130 irqfd 130; HSM signalled 130, injected 130; vm2 stopped, io_req 1590 unhandled 1 hsm 1720 (hsm = io_req + 130 kernel-handled)
DM-019: VM2 hwrng virtio_rng.0 (line 100), two 4 KiB reads differ, 256 distinct byte values, virtio3 interrupts 130; vm2 rng bytes 8320 refused 0
Linux XVM PASS
```

HSM-011 的 `rmmod` / `insmod` 检查照旧通过。新 initramfs sha256 `0b536d4e…`（`tests/linux-gate.sha256` 第 2 行），相对
`/tmp/initramfs.cpio.gz`（`5ab68917…`）只换了 `/hsm.ko`、`/hsm_test`、`/hyper-dm`。

**变异**（每个跑完恢复，恢复后 host 测试重新通过）：

- host，16 个，全部被杀：`hsm_ioeventfd.h` 的 flags 掩码多放 PIO、允许长度 3、去掉对齐、data 宽度只查到 4 以下、冲突只比数据、
  冲突不比地址、匹配要求等长、匹配 data 用 `<=`、匹配地址用 `<=`；`virtio_mmio.c` 的 irqfd 存在时仍走 SET_IRQLINE、kick 绕过
  DRIVER_OK 检查、ABI 门槛降到 5、`io_notifies` 不计、DATAMATCH 用 `i + 1`、kick 计数恒加 1、fd 源不启用。
- Linux gate，4 个变异 initramfs（只换 `hsm.ko` 或 `hyper-dm`，直接跑 `tests/run_linux_xvm_test.py`，不动 sha 文件），全部 exit 1：
  - A（一次四处：去掉 ioeventfd 的 `-EEXIST`、每 VM 上限 9、去掉 irqfd 的 `-EBUSY`、deassign 不查 file）：`dup 0 any 0 … full 0 other 0 …`、
    irqfd `dup 0`，四处都在那一行里显出来。
  - B（`hsm_release` 不释放）：dmesg 释放行数不对（`gone` 断言）。
  - C（io 线程不调 ioeventfd）：VM2 的 rng 照样工作，但 `io_req 130 ioeventfd 0`、`signalled 0`，计数断言失败。
  - D（DM 的 `mmio_notify` 不用 irqfd）：同样功能正常，`irqfd 0`、`injected 0`，计数断言失败。
  C 与 D 说明只看设备功能会漏掉回退，计数检查是必要的。

**flake**：本次没有遇到需要重跑的场景。

**已知缺口**：即“不做”一节，各带触发条件；时间盒内无新增。
