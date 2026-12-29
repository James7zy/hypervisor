# VM 生命周期状态机：槽位、三个状态与生命周期锁

> **Status:** Accepted（架构师，2026-12-02）。**归属:** HV-045/通用（[H-227](https://linear.app/jamestam/issue/H-227)），
> 批次 HV-Dynamic-VM。**前提:** [[0028-pause-request-vs-execution-confirmation]] 的暂停 / 静默协议、[[0025-stage2-allocator-and-vcpu-scoped-fault]]
> 的 TLBI 协议（HV-046/ARM 修订）。

到 HV-046 为止，VM 只在启动时由 `vm_configs[]` 静态创建并立即运行，“VM 处于什么状态”只能从 vCPU 状态和暂停字
推导；没有创建、启动、重置、销毁这些动作，也没有一个地方能保证“Service VM 改目标的 Stage-2 时，目标不会被
另一个 vCPU 恢复运行”（HV-046/ARM 评审发现的既有竞争）。动态 VM（DM-Core 动态部分）需要这些。

**Decision:** 每个 `vm[]` 槽位有一个生命周期状态 `lc`，取值 **EMPTY → CREATED → STARTED**；“暂停”不是第四个
独立状态，而是 STARTED 上已有的暂停字（ADR-0028），从而只有一个事实来源。所有迁移与 `HC_VM_MEM_REGION` 都在
**每 VM 的生命周期锁**下进行。

```mermaid
stateDiagram-v2
    [*] --> EMPTY
    EMPTY --> CREATED: create（vm_arch_create：二级页表、VMID/ASID；vCPU 全 OFF，vCPU0 复位）
    CREATED --> STARTED: start（vCPU0 RUNNABLE；运行期启动的入队与踢 pCPU 在片 B）
    STARTED --> STARTED: pause / resume（暂停字，ADR-0028）
    STARTED --> CREATED: reset（须已暂停且静默）
    CREATED --> EMPTY: destroy（vcpu_arch_destroy、vm_arch_destroy）
    STARTED --> EMPTY: destroy（须已暂停且静默）
```

## 规则

1. **一把锁**：每个 VM 一个 `lc_lock`（自旋锁）。create / start / reset / destroy / pause / resume 和
   `HC_VM_MEM_REGION` 都先拿它；`MEM_REGION` 在锁内检查“已暂停且静默”并完成改表与 VMID 失效，所以改表期间
   不会被 resume。锁只在 EL2 里持有，不跨越进入 guest；但一次 MEM_REGION MAP 会在锁内逐页改表（每页一次表锁与
   失效），时长与长度成正比，期间同一 VM 的 pause / resume 自旋等待——片 B 定是否给 `len` 设上限。持锁期间会踢
   pCPU、可能打印（`spinlock.h` 的规则写明了这个例外：被踢的 pCPU 与 printk 都不拿生命周期锁）。
   2026-12-26 补：~~一把锁~~ 每个 VM 还有第二把 `irq_lock`。拆除清掉 pending 之后，`HC_VM_IRQLINE` / `HC_VM_INJECT_MSI`、直通的 INTx 与 MSI、限流窗口结束时的延迟投递仍能把中断送进 VM；
   现在每个源都在 `irq_lock` 下检查 `irq_shut` 再投递。reset / destroy 在第一步拆除之前置 `irq_shut`（等进行中的投递做完）；reset 在 `ptdev_reset_vm` 重新 bind 之前清掉，那时仍 asserted 的源交给下一个 Guest，destroy 在结束时清掉，arch 拒绝 destroy 时立即清掉。
   不用 `lc_lock`：拆除持它做完功能复位（最长约 2 s）。锁序 `lc_lock` → `irq_lock` → virq、vITS、vGIC、Stage-2、定时器、调度队列锁；`ptdev_lock` 在拿 `irq_lock` 之前放掉。~~vUART 的脉冲还不经这道门（已知缺口）。~~ 2026-12-26 补：vUART 的输入与看门狗的到期也走这道门（[中断状态缺口](../superpowers/specs/2026-12-26-irq-state-gaps.md)）；看门狗第二次到期的复位请求（`vm_guest_stop`）也在同一段 `irq_lock` 里做，锁序 `irq_lock` → 看门狗锁（[Guest 停机竞态](../superpowers/specs/2026-12-26-guest-stop-race.md)）。见[hypercall 随机测试](../superpowers/specs/2026-12-26-hypercall-fuzz.md)。
2. **前置条件**：reset、对 STARTED 的 destroy 要求目标已暂停且静默（与 `MEM_REGION` 相同）；Service VM（槽 0）
   不能被 reset / destroy。“不能对调用者自己做”由片 B 的 hypercall 层检查（状态机这一层看不到调用者）。
   复位与 create 都把每个 vCPU 置为“从未运行”（`launched = false`），下次进入走 `vcpu_arch_load`，不会恢复复位前的
   CPU 状态。
3. **钩子**（arch，全部只在锁内、目标不运行时调用）：
   - `vm_arch_create(m)`：取代 `vm_arch_init`，建二级页表、分配硬件 VM 标识；失败则保持 EMPTY。
   - `vm_arch_destroy(m)`：拆二级页表、回收标识并失效；之后槽位可再次 create。
   - `vcpu_arch_destroy(v)`：清掉 vCPU 的 arch 状态（中断控制器、定时器、FP），使它可再次复位。
4. **启动路径**：`vm_init` 对每个配置槽做 create + start，行为与以前相同。
5. **范围**：本 ADR 的第一片（HV-045/通用 片 A）落地状态机、锁、钩子与启动路径；create / start / reset / destroy
   的 hypercall、HSM ioctl 与 lifeline 事件是片 B（ABI 1.2）；arm64 的 `vm_arch_destroy` / VMID 回收是 HV-045/ARM，
   在那之前 arm64 的 destroy 返回“不支持”，状态不变。

## 片 B 修订（2026-12-02）

片 B 落地运行期生命周期（ABI 1.2），并在这里补上片 A 留给片 B 的决定：

1. **hypercall**：`HC_VM_CREATE / START / RESET / DESTROY`（0x0103–0x0106），只有 Service VM 能调，且不能对自己调
   （`EINVAL`）；返回码：`EINVAL` 当前状态不允许，`EBUSY` 未暂停 / 未静默或资源不足（含 create 失败，统一为
   `VM_LC_ENOMEM`），`ENOSYS` arch 还不能销毁。**HSM ioctl 不在本片**：按 Linear 的拆分归 HSM-002（H-110）；HSM 仍
   报告 min(hv, HSM) = 1.1，直到它接上这四个调用。
2. **create 的配置来源**：槽位的静态配置 `vm_configs[id]`。运行期由 DM 提供配置是 HSM-002 / DM-004 的事。在 arm64 上，
   HV-045/ARM 之前 destroy 返回 `ENOSYS`，所以没有槽位会变成 EMPTY，create 实际只对启动时建失败的槽有用。
3. **运行期 start**：`sched_vm_start` 与 `sched_vm_pause / resume` 并列（同一个调度器包装模式），负责入队并踢 pCPU。
4. **查询字追加字段**：`[35:34]` 生命周期状态、`[39:36]` 最近一次 lifeline 事件、`[47:40]` 事件序号（8 位，回绕）。
   在线 vCPU 数仍是 `[31:17]`，**读者必须加掩码**（以前不加掩码的两个 SVM 用例已改）。
5. **lifeline**：只记录 guest 自己造成的事件——PSCI `SYSTEM_OFF`（1）与 `SYSTEM_RESET` / `SYSTEM_RESET2`（2）。事件
   与序号存在 VM 上，跨 reset / create 保留，消费者比较序号；每次都在 Service VM 的 upcall 线上打一个脉冲（与 io_req
   共用，HSM 收到后查询即可）。guest 的关机 / 重启请求本身只让它的 vCPU 全部 OFF，下一步由 Service VM 决定。对
   Service VM 自身发布的事件没有意义。
6. **静默的含义加强**：暂停的 pCPU 在确认（ack）之前保存仍在硬件上的该 VM 的 vCPU——RUNNING（排除时）、RUNNABLE
   （暂停的踢核先被当成抢占）、BLOCKED_IO（H-179 的阻塞点不保存）。BLOCKED 已由 `vcpu_arch_block` 保存，~~但它的
   物理定时器仍是唤醒源，EL2 背景定时器与踢核仍可能写它的 vGIC 影子，所以~~**不**在确认前再保存（再保存会让它
   永远醒不来）。因此复位的安全性靠：vCPU 全部置 OFF 且“未运行过”，下次进入由 `vcpu_arch_load` 全部重新初始化。
   **2026-12-28 修订（确认之前放手）**：确认的 pCPU 不再持有这个 VM 的任何 vCPU。以前 BLOCKED 和 OFF 的 vCPU 留在硬件上，
   确认之后仍会被再保存一次（x86 上，上一代 guest 的 FP 和调试寄存器因此进入重置后的 VM），idle 窗口里的中断也会改写它。
   现在的次序是：保存（只有 RUNNING、RUNNABLE、BLOCKED_IO）→ `cur_vcpu = NULL`（RELEASE）→ 写 `pause_ack`，循环随后忘掉 `prev`。
   确认之后：
   - 要再运行这个 VM 的 vCPU，必须经过 `vcpu_arch_load` 或 `vcpu_arch_resume`；
   - BLOCKED 的 vCPU 由 `vtimer_wake_arm` 的 EL2 定时器唤醒，不靠留在硬件上的 CNTV；
   - idle 窗口里的中断看到 `current_vcpu()` 为 NULL，不碰任何 vCPU：kick 直接返回，vtimer PPI 只降优先级，维护中断关掉 `ICH_HCR_EL2`，PMU PPI 屏蔽（下次 `vcpu_arch_resume` 再使能），
     并唤醒绑定在本 pCPU 的 PMU vCPU，否则 BLOCKED 的那个等不到下次 resume（同日补，[lost-wakes](../superpowers/specs/2026-12-28-lost-wakes.md)）；
   - 队列里的旧条目可能比这个 VM 活得久：VM 重建后换了 pCPU，`sched_loop` 取出时按绑定丢弃它。
   查询位的含义不变（ADR-0028）：这仍不是对 DMA、TLB 和中断发布者的承诺。见 [spec](../superpowers/specs/2026-12-28-lifecycle-model.md)。

   ```mermaid
   sequenceDiagram
       participant S as Service VM
       participant P as pCPU 的 sched_loop
       participant V as vCPU（内存）
       participant I as 同一 pCPU 的 idle 窗口
       S->>P: PAUSE：暂停字，kick
       P->>P: 安全点：prev 属于这个 VM
       alt RUNNING / RUNNABLE / BLOCKED_IO
           P->>V: vcpu_arch_put
       else BLOCKED / OFF
           Note over P,V: 已保存 / 没有要保存的
       end
       P->>P: cur_vcpu = NULL（RELEASE）
       P-->>S: pause_ack = 暂停字（RELEASE）
       P->>P: 忘掉 prev
       S->>V: reset / destroy：现在只有它在写
       I->>I: 中断：current_vcpu() 为 NULL，不写 V
   ```
7. **复位丢弃的与保留的**：丢弃待处理的 SPI / SGI、vCPU 正在等待的 MMIO 访问（等待标记清除、槽位释放）；
   `HC_IO_REQ_DONE` 在生命周期锁内，晚到的完成找不到等待者（`EBUSY`）；HV-045/ARM 起 arm64 的 `vcpu_arch_destroy`
   还清零寄存器（x0–x30 等）、EL1 状态、FP/SIMD 与定时器。保留：内存（DM 拉起的 VM 在 destroy 后由 DM 清零，HV-035，见 ADR-0038）、经 MEM_REGION 做的 Stage-2
   修改、~~vGIC 分发器 / 重分发器仿真状态（只有 create 重置它）~~、virq 线的认领与电平、ptdev 绑定。
   **2026-12-12 修订**：现在优先级和路由会影响投递，guest 残留的使能、优先级和路由会让下一个 guest 收到不该收的中断或收不到中断，所以 reset 也恢复 vGIC：guest 可写的分发器 / 重分发器寄存器和 vITS 回到复位值（`vgic_vm_reset`，由 vCPU0 的 `vcpu_arch_reset` 调用，在 `ptdev_reset_vm` 之前）；hypervisor 自己的 `pt_phys`（直通绑定）与 `resample` 位保留。见 [spec](../superpowers/specs/2026-12-12-arm-vgic-reset.md)。
   **DM 的义务**：reset 前排空该 VM 的 io 请求、拉低它驱动的电平线并释放直通（`PTDEV_RELEASE`）；否则晚完成的
   请求会让槽位停在 COMPLETE（下次访问用不了），电平线在重启后不会再有上升沿。
8. **`vcpu_arch_reset` 在 Service VM 的 pCPU 上执行**（锁内），并打印启动行；它只写 vCPU 结构，不能改调用核的活动
   寄存器（arm64 的 `ICC_SRE_EL2` 写入是幂等的）。
9. **MEM_REGION 的 `len` 不设上限（当前）**：锁内时长与长度成正比，期间同一 VM 的 pause / resume 自旋；只有 Service
   VM 能调。ponytail：当 DM 会在别的 vCPU 驱动生命周期时映射大区域（DM-004）再分批或设上限。

## DM-003 修订（2026-12-02）

规则 5 的 lifeline 有了消费者：HSM 在 upcall 后查询登记了 eventfd 的 VM、序号变了就通知 DM（[[0040-vm-events-to-the-device-model]]）；
DM 拉起的 VM 的 guest 重启由 DM 复位 + 重新装载 + 再启动，关机由 DM 销毁。静态 VM 仍无人处理（H-247）。
规则 7 的 DM 义务：DM 在复位前撤下 io_req 消费者（排空请求）并把自己的 virtio 设备复位到 status 0；它只驱动边沿线、没有直通。

## HV-045/ARM 修订（2026-12-02）

arm64 的钩子落地（H-235）：

1. **页表**：每个 VM 的 Stage-2 根页改从表页池分配（不再是 `[NR_VMS]` 静态数组）。`vm_arch_destroy` 把全部表页
   （含根页）还回池；建表失败时也把已取的页全部还回。建表、拆表、地址查找（`HC_VM_GPA2HPA`）与区域修改都持同一把
   表锁（`s2_op_lock`）——运行期可能一边建 / 拆一个 VM，一边改 / 查另一个 VM。
2. **VMID**：仍按槽位静态绑定（`vm_configs[id].arch.vmid`），不做分配器：槽位数是静态的，一个槽一个 VMID 不会泄漏。
   复用的风险是旧 TLB，所以：destroy 在持锁、页尚未可被重用前，用该 VMID 自己的 VTTBR 失效（`msr vttbr; isb;
   tlbi vmalls12e1is`——isb 让 TLBI 使用刚写入的 VMID）；create 失效新 VM 的 VMID（不是调用者的）；vCPU 的全新装载
   做本 PE 的 stage-1 + stage-2 失效（`tlbi vmalls12e1`），覆盖空闲 pCPU 上残留的 VTTBR 可能引起的推测性遍历。
   ponytail：VM 数超过静态槽或配置在运行期由 DM 提供时（DM-004）做 VMID 分配器。
3. **每 VM 的 arch 状态**：`struct vm` 增加 `struct vm_arch arch`（ADR-0015 的边界：通用层只持有，不解释）。arm64：
   Stage-2 根页、vGIC 分发器 / 重分发器影子及其锁；x86 桩只有占位。`<vm.h>` 先定义 `NR_VMS / VCPUS_PER_VM` 再包含
   `<arch/vm.h>`。create 重置 vGIC 影子（锁不动）。
4. **destroy 丢弃的与保留的**：丢弃 Stage-2 表（含 MEM_REGION 的映射）、vGIC 影子（下次 create 重置）、vCPU 寄存器
   等（`vcpu_arch_destroy`）。保留：lifeline 序号、virq 认领与电平、ptdev 绑定、内存。**DM 的义务**（同 reset）：
   destroy 前 `PTDEV_RELEASE`、拉低电平线、排空 io 请求；hypervisor 侧的强制见 H-248。
5. **范围**：“guest `reboot` 后重新进入 shell”移出——需要重新装载镜像：DM 拉起的 VM 归 DM-003 / DM-004，静态 VM
   归 H-247。
6. **QEMU 看不到的**（需要真机，RK3588）：推测性遍历经残留 VTTBR 植入的 TLB、`msr vttbr` 后缺 isb、多 PE 共享 TLB。
   这些靠代码审查与上面的协议保证；QEMU 场景只证明不泄漏（表页池 256 页，300 次 create / destroy，每次漏一页就会耗尽）。

## HV-045/AMD 修订（2026-12-02）

AMD SVM 的钩子落地（H-253）：

1. **页表**：每个 VM 的 NPT（4 级、每级 U = 1）从通用表页池分配，同 HV-045/ARM 第 1 条；`vm_arch_destroy` 持表锁把全部
   表页（含根页）还回池，建表失败时也全部还回。只映射 VM 的 RAM、2 MB 页（4 KB 页与编辑归 HV-046/AMD）。
2. **ASID**：与槽位静态绑定（ASID = `vm_configs[id].arch.vmid`，同 ARM 的 VMID），不做分配器和代际号；建 VM 时拒绝与
   其他配置同 `vmid`。复用安全的理由：create / reset / destroy 都把 vCPU 标为未运行，它们的下一次进入必经
   `vcpu_arch_load`，load 置 `TLB_CONTROL` = 1，在该 pCPU 上刷新全部 ASID；vCPU 静态绑核，旧化身留下 TLB 项的 pCPU
   正是新化身首次装载的那些。与 ARM 不同，destroy 时不必刷：#VMEXIT 后没有寄存器还指着旧 nCR3，不存在 ARM 那种经残留
   VTTBR 的推测性遍历。ponytail：VM 数超过 ASID 数、vCPU 可迁移、或 load 不再刷新时，改成带代际号的分配器。
3. **QEMU 看不到的**（需要 AMD 真机）：`TLB_CONTROL` 的实际语义、按 ASID 标记的 TLB 与页遍历缓存、FlushByAsid。QEMU
   在 VMRUN 时重载 CR3、整体刷新，永远看不到旧翻译；QEMU 场景只证明不漏页（256 页的池，300 次 create / destroy）
   以及暂停 / 复位 / 重建后的 VM 能再跑。

## HSM-002 修订（2026-12-02）

HSM 把四个调用暴露给用户态（H-110，HSM ABI 1.2）：

1. `HV_HSM_IOCTL_VM_CREATE / START / RESET / DESTROY`（`'H'` 18–21，参数 vmid）各对应一个 hypercall，错误码照常映射。
   HSM 不保存 VM 对象：hypervisor 的生命周期状态是唯一事实来源。
2. **HSM 一侧的信任边界**：HSM 的 io_req 消费者仍在服务某个 VM 时，对它的 RESET / DESTROY 返回 `EBUSY`（持消费者锁
   检查，ATTACH 插不进来）。否则 hypervisor 释放了 io_req 槽，消费者却还欠着请求：之后的 COMPLETE 会落到新一代 VM
   的请求上，或者 DONE 永远 EBUSY、STOP 永远 EBUSY。DM 必须先 STOP（STOP 本身在有欠账时拒绝），即片 B 修订 7 的
   “排空 io 请求”义务在 HSM 处被强制。
3. 片 B 修订 2 更正：运行期由 DM 提供配置归 **DM-004**（不是 HSM-002）。没有“创建 vCPU / 设置初始寄存器”的调用：
   create 用槽位静态配置，入口与启动寄存器来自它；DM-002/ARM 把镜像装到配置的地址。

## DM-004 修订（2026-12-02，ADR-0038）

`HC_VM_MEM_REGION` 的目标状态规则放宽并写明：CREATED（从未运行，create 已失效其 VMID）可直接改表；STARTED 仍须已暂停
**且**静默；EMPTY 返回 EINVAL（没有表）。post-launched 的目标（ADR-0038）的 MAP 只能落在它的 RAM 窗口内。

## DM-004 片 B 修订（2026-12-02，ADR-0038 规则 5）

HSM 的 DESTROY 在消费者锁之后再取 `mem_lock`（锁序 `consumer.lock` → `mem_lock`），hypercall 成功后才释放该 VM 经
`SET_MEMSEG` 固定的页；RESET 保留它们（Stage-2 映射也保留）。

## HV-048 修订（2026-12-03）：直通绑定随生命周期处理

规则 7 与 HV-045/ARM 修订第 4 条里“DM 的义务：reset / destroy 前 `PTDEV_RELEASE`”改由 hypervisor 兜底（H-248）。DM 漏做时原来有两个问题：destroy 后再 create，ptdev 表仍绑着这条线，arm64 的 `pt_phys` 却已清零，物理 SPI 被当成软件 LR 注入、永不 deactivate；`PTDEV_ASSIGN` 与 create 并发时写入会丢。

1. **destroy 释放**：`vm_destroy` 在 `iommu_vm_release` 之后调用 `ptdev_release_vm`，逐个静默物理源（`vm_arch_ptdev_unbind`）并放回线和所有权。与 ACRN `shutdown_vm` 释放 ptirq 的做法一致。x86 的 `x86_vm_pt_release` 随之删除；create 失败时 `x86_vm_pt_assign` 自己撤销已做的绑定。
2. **reset 保留并重新布置**：绑定属于这个 VM 的设备，reset 不拆（ACRN `reset_vm` 也不动 ptirq）。但旧 guest 不会再 EOI，被持有的源会一直屏蔽（x86）或一直 Active（arm64 HW=1，它的 LR 随复位丢了），所以 `vm_reset` 调用 `ptdev_reset_vm`：逐个 unbind、拉低电平线、清掉“等 EOI”状态，再 bind。arch 不再接受的源就释放。
3. **锁**：`HC_PTDEV_ASSIGN` / `RELEASE` 持目标 VM 的生命周期锁；锁序是生命周期锁 → `ptdev_lock` → arch（IOAPIC / GIC）。EMPTY 槽拒绝 `ASSIGN`：没有配置可路由，也不会有 destroy 来释放它。
4. **DM 的义务**变为建议：先 `PTDEV_RELEASE` 仍是正确做法（DM 知道设备是否要换 VM）。漏做时，destroy 后再 create 不再卡住；reset 在 x86 上也不再卡住。
5. **arm64 reset 的已知缺口**（已由 [OFF pending 一片](../superpowers/specs/2026-12-11-arm-vgic-off-pending.md) 补上，2026-12-11：`vgic_init` 首次装载保留 pending 集合，集合改在 `vcpu_arch_destroy` 里清，早于 `ptdev_reset_vm` 重新 bind；下面是当时的记录）：设备在 reset 时仍拉着电平线，重新 bind 后 SPI 立刻到达，被记进还没启动的 vCPU 的 `spi_pend`；这个 vCPU 第一次装载时 `vgic_init` 清掉 `spi_pend`，没有 HW LR 去 deactivate，物理 SPI 就一直 Active。x86 没有这个问题：`vioapic_reset` 屏蔽全部 vRTE，guest 解除屏蔽时经 `virq_eoi` → `ptdev_eoi` 再放开主机引脚。`HC_PTDEV_ASSIGN` 给 CREATED 状态的 arm64 VM 有同样的窗口（本修订之前就有）。现在走不到：静态 VM 不能 reset（H-247），ARM 的 DM 不做直通。触发条件：ARM 的 DM 开始做直通，或静态 VM 支持 reset；届时让 vGIC 首次装载保留直通线的 `spi_pend`，或在 guest 使能 SPI 时重新采样已拉高的直通线（`ptdev_reset_vm` 处有 `ponytail:` 注释）。

验证：host-test（`ptdev_test` 的 reset / destroy 两节、`vm_lifecycle_test` 的调用次数、`hypercall_test` 的 EMPTY 槽），x86 `lifecycle.txt` 里 Service VM 绑定 GSI 21 后 reset、destroy、再 create（失败位 0x80 / 0x100 / 0x200），两个变异（destroy 不释放、reset 改成释放）都让 gate 失败。arm64 没有专门的 QEMU 场景：它的 unbind / bind 与 HV-019/ARM 的释放 / 绑定是同一对钩子。

## HV-047 修订（2026-12-03）：静态 VM 由 hypervisor 重启

静态 VM 没有 DM 管，guest 的 reset 以前只能让它停着（H-247）。设计见
[HV-047 spec](../superpowers/specs/2026-12-03-hv047-static-vm-restart-design.md)。

1. **哪些 VM**：`vm_config.boot_len != 0` 的静态 VM（今天是 Linux profile 的 VM1）。`[ram_pa + boot_off, + boot_len)` 是
   loader 放启动镜像的窗口，`vm_init` 在 create 之前把它拷到 `boot_copy_pa`（不在任何 VM 的第二阶段里）。
2. **触发**：`vm_guest_stop(GUEST_RESET)` 暂停这个 VM、把这次暂停的暂停字记进 `vm.restart`，并 kick 它的其他 pCPU 去安全点确认。lifeline 照常
   上报，Service VM 看到的仍是一次 GUEST_RESET。关机（GUEST_OFF）不触发。暂停已由 Service VM 持有时（例如正在改第二阶段）
   不触发，VM 照旧停着：那次暂停和之后的决定仍归 Service VM。
   **对规则 5、规则 8 的例外**：对这类 VM，guest 停下之后的下一步由 hypervisor 决定；`vcpu_arch_reset` 在 VM 自己的 vCPU0
   所在 pCPU 上执行，而不是 Service VM 的 pCPU。DM-003 修订里“静态 VM 仍无人处理”、HV-045/ARM 修订第 5 条的缺口，
   对配置了启动镜像的 VM 由此关闭。
3. **执行**：vCPU0 所在的 pCPU 在 `sched_loop` 的安全点之后调 `vm_restart`，持生命周期锁（2026-12-13 起分批持锁，见下面的修订）：destroy 的主体 → 拷回启动镜像
   → 窗口以外清零 → `cpu_arch_dcache_clean`（guest 关着 MMU 启动）→ create 的主体 → STARTED，vCPU0 RUNNABLE 入队。
   重启的 VM 的 vCPU 若是本 pCPU 的 `prev`，循环把它忘掉（新的 vCPU0 在硬件上什么也没有，不能被 put）。2026-12-28 补：确认暂停时已经忘掉（规则 6 的修订），这里只是后备。
   不用 reset：reset 保留 MEM_REGION 改过的第二阶段，x86 的 `boot_params` 也只在 create 里生成（vGIC 仿真状态自 2026-12-12 起 reset 也会恢复，见规则 7 的修订）。
   这个 pCPU 在请求未完成时不进 WFI（别的 pCPU 的确认没有人通知它）。
   **2026-12-13 修订（分块写回）**：RAM 不再一次写完。destroy 之后每轮调度循环写回约 2 ms 的量，每批各自持锁，批与批之间
   照常调度同一 pCPU 上的其他 vCPU；最后一块之后才 create。写回期间 VM 是 EMPTY，`scrub_left` 非 0：`create`、
   `destroy`、`reset` 返回 EBUSY（Service VM 重试，规则 4 的“Service VM 优先”变成作用于重建后的 VM），`vm_all_off`
   当它开着；其他按状态把关的调用（pause/resume、MEM_REGION、ptdev、irq throttle）照 EMPTY 返回 EINVAL，VM_QUERY 报 EMPTY。见[分块写回](../superpowers/specs/2026-12-13-chunked-reboot-scrub.md)。
4. **Service VM 优先**：执行之前 Service VM 恢复（之后再暂停也算）、reset 或 destroy 了这个 VM，请求作废，内存不动：
   `vm_restart` 要求暂停字仍等于请求记下的那个。Service VM（VM0）不能配置启动镜像，它的 reset 是整个系统的。
   **io_req**：重启释放这个 VM 的所有槽位（与 reset 相同），但它绕过了 HSM 的“有消费者时拒绝 RESET/DESTROY”。消费者之后
   送来的 `HC_IO_REQ_DONE` 找不到等待者：vCPU 不在 RUNNING（发布到阻塞之间的窗口里它总是 RUNNING）且 `io_wait.active`
   为假时，hypervisor 释放已 COMPLETE 的槽并返回 ENODEV，HSM 丢弃这次完成，不再对 EBUSY 无限重试。
   **启动时检查**：`vm_boot_image_ok`，窗口在 VM 自己的 RAM 里、副本不与任何静态 VM 的 RAM 重叠，否则 `vm_init` 停机。
5. **新 arch 钩子** `cpu_arch_dcache_clean(p, len)`：ARM 按 `CTR_EL0.DminLine` 逐行 `DC CIVAC` 再 `DSB SY`；x86 缓存一致，
   空实现。
6. **与 HV-048 修订第 5 条**：重启走 destroy + create，直通绑定随 destroy 释放，不经过 `ptdev_reset_vm`；那一条的触发
   条件“静态 VM 支持 reset”没有因此成立。create 只恢复配置表里的绑定（x86 `x86_vm_pt_assign`）。
7. **已知限制**：
   - 执行者在 EL2 关中断做完拷贝和清零（先拷回窗口，只清窗口以外），同一 pCPU 上的其他 vCPU 这段时间停顿（ARM 上
     VM1 与 Service VM 共用 pCPU0）。其他 pCPU 上对这个 VM 的生命周期 hypercall 和 `HC_IO_REQ_DONE` 在生命周期锁上
     同样关中断自旋这么久。
   - 有 DM 服务这个静态 VM 时（DM-007 的 virtio），重启放掉 DM 的中断线（`dm_lines_off`），DM 只从 lifeline 知道发生了
     reset，要自己重新 attach。gate 里重启时没有 DM 连着。

## Considered Options

- **槽位 + 三状态 + 暂停字（选中）**：暂停的机制（纪元、每 pCPU 确认）已经过 HV-004 验证，把它并进一个新的
  PAUSED 状态会出现两个事实来源；STARTED 上的暂停字足够表达“可以改表 / 可以销毁”。
- **完整的五 / 六状态机（含 PAUSED、RESETTING、DESTROYING）**：否决（当前）：过渡态只在锁内存在，锁外看不到，
  不需要命名；PAUSED 见上。
- **用 busy 标记让 resume 返回 EBUSY**：否决：锁更简单，且同时覆盖了所有迁移之间的竞争。
- **ACRN 的 `vm_state`（POWERED_OFF / CREATED / RUNNING / PAUSED / READY_TO_POWEROFF）**：参照，但 ACRN 的暂停
  是同步的；本工程的暂停是异步请求 + 静默确认，所以暂停留在暂停字上。

## Consequences

- 改 Stage-2 与 resume 之间的竞争消失（`MEM_REGION` 在锁内检查与修改）。
- 状态查询（`HC_VM_QUERY`）报告 `lc` 与 lifeline（片 B，只追加位）。
- 槽位数仍是 `NR_VMS`（静态上限）；动态 create 只能用空槽，配置取自静态槽描述（片 B 修订 2）。
- arm64 的 destroy 在 HV-045/ARM 之前不可用；host 测试用假钩子验证通用层的配对调用与 100 次循环不泄漏。
