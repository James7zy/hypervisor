# guest 的关机 / 重启经 HSM 的 eventfd 交给 DM，DM 驱动销毁或重启

> **Status:** Accepted（架构师，2026-12-02；关卡①评审 approve with changes：1 blocker、2 major、5 minor，已并入——
> DM 侧从“线程 + 信号”改为 `ppoll`）。**归属:** DM-003（[H-131](https://linear.app/jamestam/issue/H-131)），批次 DM-Core
> 动态部分。**前提:** [[0037-vm-lifecycle-state-machine]]（lifeline：事件 + 序号存在 VM 上，每次在 Service VM 的
> upcall 线上打一个脉冲）、[[0038-dm-launched-vm-ram-from-service-vm]]。

guest 执行 PSCI `SYSTEM_OFF` / `SYSTEM_RESET` 后，hypervisor 让它的 vCPU 全部 OFF、记下 lifeline 事件、在 upcall 线上打脉冲，
“下一步由 Service VM 决定”（ADR-0037 规则 5）。可是 HSM 收到脉冲只叫醒 io_req 消费者，DM 无从得知：今天 DM 拉起的 VM2
关机后 DM 仍在 `dm_run` 里等，guest `reboot` 后也没人重新装载镜像。ACRN 的做法是 HSM 的 VM 事件 eventfd
（`ACRN_IOCTL_SETUP_VM_EVENT_FD`）加 DM 的 `vm_event` 线程；重启在 DM 主循环里做 `vm_system_reset`（复位 VM、重新装载、再启动）。

**Decision:** HSM 加 `HV_HSM_IOCTL_SETUP_VM_EVENT_FD`（ACRN 同名）：DM 为自己拉起的 VM 登记一个 eventfd；upcall 到来时
HSM 在工作队列里查询登记了的 VM 的 lifeline 序号，变了就 `eventfd_signal`。HSM 的设备 fd 支持 `poll`（有请求可取或消费者
已停时可读）。DM 单线程，用 `ppoll` 同时等 HSM fd 与 eventfd，SIGTERM / SIGINT 只在 `ppoll` 里放开；主循环按事件销毁
（关机）或复位 + 重新装载 + 再启动（重启）。

```mermaid
sequenceDiagram
    participant G as VM2 guest
    participant HV as hypervisor
    participant H as HSM
    participant M as DM 主循环（dm_run，ppoll）
    G->>HV: PSCI SYSTEM_RESET
    HV->>HV: vCPU 全部 OFF；lifeline = (2, seq+1)
    HV->>H: upcall 脉冲
    H->>H: work：VM_QUERY(2)，序号变了
    H->>M: eventfd_signal → ppoll 返回
    M->>M: 撤消费者 → 暂停静默 → VM_RESET → 重新装载 → 附着 → START
    G->>G: 重新启动到 shell
```

## 规则

1. **HSM**：`HV_HSM_IOCTL_SETUP_VM_EVENT_FD`（`'H'` 23，`{vmid, fd}`）。`vmid` 先做边界检查（信任边界）；没有 upcall 线时
   `ENODEV`（不轮询）。每个 vmid 至多一个登记（再登记 `EBUSY`；`fd = -1` 注销，只有登记的那个 fd 能注销）；登记时记下
   当前序号作为基线。登记属于调用的 fd：该 fd 关闭（DM 退出、崩溃）时注销并释放 eventfd。
   2026-12-26 补：登记还会随这个 VM 的 VM_DESTROY 成功而结束，不管是谁销毁的；结束时通知持有者一次（RESET 不结束它）。持有者用 `fd = -1` 判断：回 0 是自己的 VM，回 EINVAL / EPERM 是已被销毁。DM 登记被拒时不再照常启动。不加 ABI，见 [VM 被别的进程销毁之后](../superpowers/specs/2026-12-26-vm-event-after-destroy.md)。upcall ISR 只在有登记时
   `schedule_work`（ISR 里不做 hypercall）；work 对每个登记查一次 `VM_QUERY`，序号与上次不同就 `eventfd_signal(ctx)`
   （6.12 的单参数形式）。卸载时 `free_irq` 之后再 `cancel_work_sync`，然后释放全部登记。work 不拿 `consumer.lock` /
   `mem_lock`，只拿新的 `event_lock`。
   **`poll`**：HSM fd 加 `.poll`，在 `dm_wq` 上等；消费者在跑且有 `ready` 的请求、或消费者已停（`WAIT` 会返回 `ENODEV`）
   时可读。
2. **事件内容**：eventfd 只说“有事”；DM 读完后自己 `VM_QUERY` 取事件码与序号（lifeline 只存最近一次）。
   ponytail：两次事件落在一次读之间只看到后一个——今天两种事件都让 vCPU 全部 OFF，处理只取决于最后那个；事件种类变多
   （RTC、三重故障一类）时改成 ACRN 的共享环。
3. **DM 单线程等待**：`dm_run` 进入时屏蔽 SIGTERM / SIGINT，循环顶上检查停止标志，然后
   `ppoll({HSM fd（附着时）, eventfd（有时）}, 原来的信号掩码)`——信号只能在 `ppoll` 里送达，“查完标志、进入阻塞”之间
   不会丢；HSM fd 可读才调 `WAIT`（不会阻塞）；eventfd 可读则读空它、走与停止相同的撤消费者路径，返回 `DM_VM_EVENT`。
   退出时恢复信号掩码。没有设备时 `launch_boot` 用同一套 `ppoll` 只等 eventfd。这也关掉了 `dm_run` 原有的 ponytail
   （信号落在检查与等待之间）。不用线程：线程 + 信号会丢唤醒，SIGTERM 还可能投给别的线程。
4. **DM 主循环（`launch_boot`）**：
   - **GUEST_OFF（1）**：打印 `dm: vmN powered off`，撤消费者（`dm_run` 已做）→ 暂停静默 → 销毁 → 退出码 0。
   - **GUEST_RESET（2）**：打印 `dm: vmN reset by the guest`，撤消费者 → 暂停静默 → `VM_RESET`（ADR-0037：要求已暂停
     静默；复位后 CREATED、已恢复、内存与 Stage-2 保留）→ **不**再 `VM_CREATE`、**不**再 `SET_MEMSEG`（HSM 每 VM 一段，
     会 `EBUSY`）→ DM 复位自己的设备（ACRN `vm_reset_vdevs`：每个 virtio-mmio 设备回到 status 0，丢掉未送达的数据与旧的
     队列地址）→ 重新装载 Image / initrd / DTB（内核自己清 BSS）→ 有设备则重新附着 → `VM_START`。DM 只驱动边沿线，没有
     电平线要拉低；没有直通要释放（ADR-0037 规则 7 的 DM 义务其余都是空的）。
     2026-12-26 补：这里只写了 virtio-mmio。现在 `virtio_reset_all` 之后还有 `pci_reset_all`：PCI 设备（xHCI、ivshmem、virtio-pci）
     的配置空间、BAR、MSI-X 回到 VM 创建时的状态，xHCI 做一次 HCRST。DM 现在也驱动 INTx 电平线：hypervisor 在 `VM_RESET` 时释放它们，
     DM 随之忘掉线状态。见 [PCI 侧随机测试](../superpowers/specs/2026-12-26-dm-pci-input-fuzz.md)。
   - **登记时机**：`SETUP_VM_EVENT_FD` 在 create 之后、第一次 `VM_START` 之前（lifeline 跨 destroy / create 保留，登记早于
     任何 guest 事件，基线才对）；每次 `VM_START` 之前读空 eventfd 并重取基线序号。
     2026-12-28 补：登记现在紧跟 VM_CREATE，早于亲和性、内存和设备。读空 eventfd 会把“VM 已被销毁”的通知一起读掉，所以读空之后要再问一次归属，才能 ATTACH 和 START。见 [DM 运行期间，VM 被别的进程改了状态](../superpowers/specs/2026-12-28-dm-foreign-lifecycle.md)。
   - **计数**：每次撤消费者，HSM 报告的已处理数**累加**进 `hsm_handled`（重新附着时 HSM 的计数从 0 开始），与 DM 的
     `handled` 可比。
   - **SIGTERM/SIGINT**：与现在相同（暂停静默 → 销毁）。
     2026-12-28 补：所有销毁都经过 `launch_stop`：先问归属，按 VM 的实际状态暂停，注销时再确认一次，才销毁；VM 已是别人的就不动它。实时 VM 仍归自己而且还在运行才留下。
   - 重启次数不设上限；ponytail：guest 在启动早期反复重启会让 DM 一直重载——出现时加计数与退避。
5. **静态 VM 不在本 ADR**：VM1 的关机 / 重启仍由 hypervisor 停下、无人重载（H-247）；lifeline 对它照常记录，只是没人登记。

## 设计模式

- 选用：**Observer**（HSM 是被观察者，eventfd 是唯一的订阅；与 ACRN 相同）；DM 主循环是一个小的**状态机**
  （运行 → 关机 / 重启 / 停止），分支写在 `launch_boot` 里，不建状态表。等待是单线程的事件循环（Reactor 的最小形态：
  一个 `ppoll`，两个源）。
- 放弃：按事件注册处理函数的表（ACRN `vm_event_proc` 的 Command 表）——只有两种事件；DM 侧轮询（见下）。

## Considered Options

- **eventfd + 工作队列 + `ppoll`（选中）**：中断驱动，与 ACRN 的接口同名；HSM 多约 90 行（含 `.poll`），DM 不加线程。
- **DM 事件线程 + SIGUSR1（原提案，关卡①否决）**：信号落在“查标志”与阻塞 `WAIT` 之间会丢唤醒（guest 关机后不再有
  io_req，DM 永远等），SIGTERM 也可能投给事件线程。
- **DM 每秒 `VM_QUERY` 轮询（定时器打断 `WAIT`）**：零 HSM 改动；否决：与 HSM-007 “中断驱动、不轮询”的取向相反，空闲时也
  每秒一次 hypercall，事件延迟 1 s。
- **让 io_req 的 `WAIT` 在 lifeline 变化时返回特殊码**：否决：把生命周期事件塞进 io_req 的 ABI，且没有消费者（DM 没设备）
  时收不到。
- **ACRN 的共享事件环**：推迟（规则 2 的 ponytail）。

## Consequences

- hypervisor ABI 不变（仍是 1.2：只用已有的 `VM_QUERY` 与 upcall）；HSM 只追加一个 ioctl 与 `.poll`（同 `SET_MEMSEG` 的
  做法），旧 HSM 返回 `ENOTTY`，DM 当作“收不到事件”并打印一行。
- 批次出口之后的生命周期验收：DM 拉起 VM2，guest `reboot -f` 后重新进 shell，`poweroff -f` 后 DM 销毁 VM 并以 0 退出。
- 第一次让 Linux guest 复位后再启动：复位保留的分发器 / 重分发器状态（ADR-0037 规则 7）靠 Linux 的 GIC 初始化清掉
  使能与 active 位，只有 gate 证明。（2026-12-12：ADR-0037 规则 7 已修订，reset 恢复 vGIC 寄存器，不再依赖 guest 的 GIC 初始化。）
- **已知缺口**：两事件之间的合并（规则 2）；重启无退避（规则 4）；DM 被 SIGKILL 后登记随 fd 释放，事件无人处理（与 H-245 一致，
  恢复办法同 DM-005/ARM 的 devlog；2026-12-24 补：现在可以用 `hyper-dm --vmid N --reclaim` 销毁这个 VM、收回 RAM，再重新启动，
  但新 DM 仍不能接管它的设备，见[报告](../reports/2026-12-24-dm-reclaim.md)。`--reclaim` 也用这份登记判断 DM 是否还活着）；VM2 的 gate 步骤改为以 `poweroff -f` 结束后，`launch_boot` 的“信号 → 销毁”路径不再有
  gate 覆盖（`dm_run` 的信号路径仍由 VM1 的 DM 步骤覆盖）。

## 分片与估计

单片，约 2 天（`ppoll` 改动多半天）：HSM ioctl、work 与 `.poll`，DM 的 `ppoll` 与主循环、设备复位、`vm_reset` 封装、gate 步骤、文档。
