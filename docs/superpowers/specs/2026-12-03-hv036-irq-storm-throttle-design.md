# HV-036：中断风暴的注入限流

**状态**：实现完成，gate 全部通过，待关卡②（2026-12-03）。
**Linear**：H-187（HV-Extended）。**架构覆盖**：通用（实现在通用 virq 核心上）。arm64 有 QEMU 场景；x86 编译并跑 `make test-x86`，没有专门的 x86 场景（见“不做”）。
**2026-12-28 补**：`test-qemu-throttle` 不再量停顿，A、B 两段改成 VM1 要一批、VM0 发一批，按次数判。下文的停顿检查和 B 段上限是旧场景的（[spec](2026-12-28-wall-clock-scenarios.md)）。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。

## 目标

一个 VM 的中断风暴不能拖垮与它共用 pCPU 的其他 VM。Service VM 通过 hypercall 让 hypervisor 对指定 VM 的虚拟中断注入限流。
**不做自动检测**：什么时候限、限多少由 Service VM 决定。

## 现状（`git grep` 核实）

- **注入路径**：所有共享线（ARM 的 SPI、x86 的 GSI）都经 `common/irq/virq.c`：`virq_set_level` / `virq_pulse` / `virq_eoi`
  在 `virq.lock` 下核对所有权、记线状态，放锁后由 `deliver()` 调 `vcpu_arch_virq_raise`（ADR-0033 的锁序：virq → arch，不回 virq）。
  来源有四种：`VIRQ_SRC_VUART`、`VIRQ_SRC_DM`（`HC_VM_IRQLINE`）、`VIRQ_SRC_PTDEV`（`ptdev_irq`）、`VIRQ_SRC_HV`（io_req upcall）。
- **代价在哪**：arm64 的 `vgic_inject_spi` 每次投递都给目标 pCPU 发一次 kick（`gic_kick_pcpu`）。guest 看到的中断次数会被
  vGIC 的 pending 位合并，但每个 kick 都让目标 pCPU 退出一次。下面的 QEMU 数据显示，不限流时 VM1 最长有 87–200 ms 没有任何进展。
- **统计**：HV-022 只有每 vCPU 的计数（`vcpu_stats.line` 在 arm64 `vcpu_arch_virq_raise` 里加一）。票面说的“阈值告警”在代码里**不存在**
  （`git grep -i "threshold\|alarm" hypervisor` 无结果）。Service VM 目前只能从 EL2 shell 的 `vcpu_stats` 看到计数；把它交给 Service VM 不在本票范围。
- **定时器**：ADR-0041 的 `hv_timer`，每 pCPU 一个队列，`hv_timer_add` 只能挂在调用者自己的 pCPU 上，回调在放掉队列锁之后执行。
- **ACRN 参照**：`common/ptdev.c` 的 `ptirq_interrupt_handler`：VM 的 `intr_inject_delay_delta > 0` 时，直通中断的注入推迟这么久；
  定时器已经在跑时新中断只入队、不再加定时器（合并）。设置入口是 `hcall_vm_intr_monitor` 的 `INTR_CMD_DELAY_INT`（单位 ms，0 = 取消），
  只限直通中断，Service VM 自己不限。

## 决定

### 模型：每 VM 一个限流窗口

`struct virq_table` 加四个字段：`thr_period`（计数器单位，0 = 关）、`thr_open`、`thr_pend[VIRQ_MAX/32]`（每线一位）、`thr_timer`。

- **窗口**：限流打开时，第一次投递立即进行，同时开一个 `thr_period` 长的窗口（在当前 pCPU 上挂 `thr_timer`）。
  窗口内的投递不进行，只在 `thr_pend` 里置位，同一条线多次到达只留一位。
- **窗口结束**（`throttle_end`，定时器回调）：在 `virq.lock` 下取走 `thr_pend` 并逐条判断：
  - 边沿线：投一次（多次到达合并成一次，**不丢**）；
  - 电平线：只有仍拉高才投，带回原来的 flags（软件电平线 `VIRQ_RAISE_RESAMPLE`，直通线 0）；
  - 已被释放、改了归属的线：不投。

  有东西投出去，就把这次投递当成下一个窗口的第一次，接着开下一个窗口；什么也没有就关窗。投递在放锁之后，锁序不变。
- **结果**：每个窗口最多一次“投递事件”，同一条线每个窗口最多投一次。与 ACRN 的区别是第一次投递不延迟（ACRN 每次都推迟 delta），
  不在风暴中的 VM 没有额外延迟；上限一样是“每个间隔一次”。
- **哪些来源受限**：`VIRQ_SRC_DM` 和 `VIRQ_SRC_PTDEV`。直通是主要的风暴源；DM 的软件线也限，因为 guest 驱动的虚拟设备
  （virtio 完成中断等）同样能被 guest 推成风暴，而且 Service VM 要限的是“这个 VM 的注入”，与来源无关。
  `VIRQ_SRC_VUART`（hypervisor 的控制台）和 `VIRQ_SRC_HV`（io_req upcall）不限：它们是 hypervisor 自己的线，速率由 guest 自己的退出决定。
- **三个注入点都过闸**：`virq_set_level` 的上升沿、`virq_pulse`、`virq_eoi` 的电平重采样（否则一条一直拉高的电平线在 EOI 后立即重投，仍是风暴）。
  直通电平线的 EOI 走 `ptdev_eoi`，不是投递，不过闸；直通源在 arm64 上 HW=1 一直 active、在 x86 上 IOAPIC 引脚一直屏蔽，直到窗口结束后 guest 处理完。
- **改间隔**：`virq_throttle` 只改 `thr_period`。正在跑的窗口保留原来的截止时间；改成 0 后新投递立即进行，已挂起的在那个窗口结束时照常投出，然后不再开窗。

### 锁与定时器

- 锁序：`virq.lock` → `hv_timer` 的队列锁。定时器回调执行时不持队列锁，先取 `virq.lock`，所以没有环。
- `hv_timer_add` 只在 `thr_open == false` 时调用（定时器不在任何队列上），或在回调里（已被 `hv_timer_expire` 摘下），挂在当前 pCPU。
  满足 ADR-0041 “只能挂自己的 pCPU、不能挂在别人的队列上”的约束。
- **拆除**（`virq_throttle_reset`）：在锁内把 `thr_period` 清 0、清 `thr_pend`、`thr_open = false`，放锁后 `hv_timer_del`。
  已经过了锁的回调在拆除取锁之前就挂好了定时器，`del` 会摘掉它；还没取到锁的回调看到 period 为 0、没有挂起，不会再挂。
  `thr_period` 只由 hypercall 改，hypercall 与拆除都持 VM 的生命周期锁，所以拆除放锁到 `del` 之间不会有人开新窗口。
- 拆除由 `vm_lifecycle.c` 的 `dm_lines_off` 调用，所以 create / reset / destroy 都会关掉限流、丢掉挂起：重启后的 guest 从不限流开始，
  旧 guest 的中断对它没有意义（与 `dm_lines_off` 放掉 DM 线同一个理由）。
- 已知窗口：回调放锁后投递时，VM 可能正被复位。这与 `ptdev_irq`、`virq_pulse` 现有的“锁内核对、锁外投递”是同一个窗口，没有新增。

### Hypercall：`HC_VM_IRQ_THROTTLE`

`HC_NR(HC_MOD_IRQ, 6)` = `0x0406`，ABI **1.4**（ADR-0035 规则 1：新调用只加 minor）。

| 参数 | 含义 |
|---|---|
| a1 | 目标 vmid；不能是调用者自己 |
| a2 | 两次投递之间的最小间隔，微秒；`0` = 关；上限 `HC_IRQ_THROTTLE_MAX_US`（1 s） |

| 返回 | 条件 |
|---|---|
| `HC_OK` | 设置成功 |
| `HC_EPERM` | 调用者不是 Service VM（表里的 `HC_ROLE_SERVICE`） |
| `HC_ENODEV` | vmid 超出 16 位或不存在（`vm_arg_target`，与生命周期调用一致） |
| `HC_EINVAL` | 目标是调用者自己；a2 超过上限；目标槽是 EMPTY（否则限流会留给下一个 guest） |

微秒换算成计数器单位：`a2 * cpu_arch_timer_freq() / 1000000`，a2 ≤ 10⁶、频率 ≤ 几 GHz，不会溢出。单位用微秒而不是 ACRN 的毫秒：QEMU 场景要用 5 ms，真机上 1 ms 以下也有意义。

**HSM / DM**：HSM 的 `hsm_hc.h` 里没有这个号，也没有对应的 ioctl。HSM 报告的 minor 是 min(hypervisor, 自己) = 1.3，所以 Linux gate 的版本期望不变。
接到 HSM/DM 要重建 pinned initramfs，记为已知缺口（见“不做”）。

```mermaid
sequenceDiagram
    participant S as Service VM
    participant H as hypercall.c
    participant C as virq 核心（VM1）
    participant T as hv_timer（当前 pCPU）
    participant A as arch（vGIC / vLAPIC）
    S->>H: HC_VM_IRQ_THROTTLE(1, 5000 µs)
    H->>H: 角色、vmid、上限、生命周期锁
    H->>C: virq_throttle(VM1, period)
    Note over C: 风暴：DM 或直通线连续到达
    C->>A: 第一次：立即 raise
    C->>T: 开窗：hv_timer_add(now + period)
    C->>C: 窗口内：thr_pend 置位（合并）
    T->>C: 窗口结束：throttle_end
    C->>C: 锁内取走 thr_pend，筛掉已放掉/已拉低的线
    C->>T: 有投递 → 开下一个窗口
    C->>A: 放锁后逐条 raise（边沿一次，电平带原 flags）
```

### GoF 对照

- **Proxy（保护代理）的最小形态**：`held()` 站在 `deliver()` 前面决定“现在投还是先存着”，调用方与 arch 都不知道它存在。没有另建对象或函数指针表，就是三个注入点上的一个判断。
- **Command 队列**：放弃。挂起的不是“命令”而是“这条线欠一次投递”，一个位就够，边沿合并正是想要的语义；队列会把风暴原样保存下来。
- **Strategy（可换的限流策略）**：放弃。只有一种策略，Service VM 只给一个间隔；ponytail 规则不为“以后可能”加间接层。
- 没有新增 arch 钩子：用的是已有的 `hv_timer`、`cpu_arch_now`、`cpu_arch_timer_freq`、`current_vcpu_id`，所以 `arch-hook-contract.md` 不变。

## 不做

- **自动检测与阈值告警**：票面明确不做。HV-022 也没有告警可以接；把计数交给 Service VM 另开票。
- **HSM ioctl 与 DM 命令**：需要改 HSM、DM 并重建 pinned initramfs（`/tmp`，本票不碰）。触发条件：DM 需要按策略限流时（DM-Extended 批次），
  在 `hsm_hc.h` 加 `0x0406`、在 uapi 加 ioctl、HSM 的 minor 升到 4。
- **按线限流**：一个 VM 一个间隔，与 ACRN 相同。一个 VM 里只有一条线在风暴时，其他线最多被拖一个间隔。
  这是选定的语义，不是临时简化；出现“某条线必须低延迟”的需求时，再改成每线一个间隔。
- **x86 的 QEMU 场景**：通用代码在 x86 上编译、`make test-x86` 回归；x86 没有 DM 驱动的 SVM 用例框架去造风暴，没有新增场景。
- **MSI**：还没有 MSI 注入（`HC_VM_INJECT_MSI` 是 ENOSYS），所以也没有 MSI 限流。

## 验证

- **host-test**（`tests/host/virq_test.c`，桩出 `hv_timer_add/del` 与时钟，手动调用回调模拟窗口结束）：
  - 边沿风暴：第一次立即投，50 次合并成窗口结束时的 1 次；有投递就开下一个窗口，空窗口后关窗；两条线在同一窗口都投；
  - 其他 VM、`VUART`、`HV` 来源不受限；关闭限流后立即投，已挂起的在窗口结束时仍投；
  - 电平：窗口内拉高又拉低不投；仍拉高就投并带 `VIRQ_RAISE_RESAMPLE`；EOI 重采样也被限；直通电平线 flags 为 0；挂起期间被释放的线不投；
  - 拆除：丢掉挂起、关掉限流，晚到的回调什么也不做。
  - `hypercall_test.c`：号码 `0x0406`、版本 1.4、非 Service VM → EPERM、自己 → EINVAL、vmid 不存在 / 超宽 → ENODEV、超过 1 s → EINVAL、EMPTY → EINVAL、换算结果。
  - `vm_lifecycle_test.c`：create、reset、destroy 各调用一次 `virq_throttle_reset`。
- **QEMU 场景 `test-qemu-throttle`（进 `make test`，svm_dual，两个 VM 同一个二进制）**：VM0 用 `HC_VM_IRQLINE` 对 VM1 的边沿线 40 连续脉冲，每个阶段后在线 41 打一个标记：
  - A：不限流风暴 200 ms；
  - B：限流 5 ms 后同样的风暴：线 40 的投递次数 ≤ 200/5 + 2 = 42；
  - C：限流 300 ms，背靠背两次脉冲 + 标记：第一次立即到，第二次与标记被扣住约 300 ms 后一起到（C = 2，延迟 ≥ 250 ms）。
  - VM1 记录每个阶段里两次循环之间最长的停顿：B 的停顿必须短于 A，且短于 5 ms。
  - 负例：VM0 限自己 → −1；vmid 7 → −4；超过上限 → −1；VM1 调用 → −2。
  - 验收口径的调整：票面写的“VM1 观察到的中断率降到配置值以下”在 arm64 上不能区分有无限流——不限流时 vGIC 的 pending 位已经把
    大部分脉冲合并了（A 阶段 VM1 只看到 1–20 次）。风暴的真实代价是每个脉冲一次的 kick，所以用 VM1 自己的最长停顿作进展指标，
    投递次数的上限（B）与“最后一个不丢”（C）照票面保留。
- **变异**（每个新检查一次，跑完恢复）：见“结果”。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`virq` 198 条断言、`hypercall` 255 条、`vm_lifecycle` 399 条全部通过 |
| `make test`（4 项静态检查 + 37 个 QEMU 场景） | 退出码 0；37 个 `ALL PASS`，唯一的 FAIL 行是 pause-fault 有意的反向判定 |
| `make test-linux`（`LINUX_INITRD=/tmp/initramfs-pre-dm015.cpio.gz`，与本分支 pin 的 sha256 一致） | 退出码 0，`Linux XVM PASS`；HSM 仍报告 1.3 |
| `make test-x86` | 退出码 0，全部 x86 场景通过 |
| `test-qemu-throttle` 单独连跑 5 次 | 全部通过。B 阶段每次 41 次（上限 42）；C = 2，延迟 300 ms；VM1 最长停顿：A 87–200 ms，B 0.03–0.16 ms；A 阶段 VM1 看到的次数 2–18 |

**变异**（每个跑完恢复，13 个 host 变异 + 2 个 QEMU 变异，全部被杀死）：

| 变异 | 杀死它的检查 |
|---|---|
| 窗口内不记 `thr_pend`（直接丢） | `virq_test`（18 条断言失败） |
| 窗口结束后不开下一个窗口 | `virq_test`（13） |
| 所有来源都限（vuart、upcall 也被扣） | `virq_test`（5） |
| 窗口结束时不再检查电平线是否仍拉高 | `virq_test`（8） |
| 窗口结束时丢掉 `VIRQ_RAISE_RESAMPLE` | `virq_test`（2） |
| 拆除时不清 `thr_pend` | `virq_test`（2） |
| 拆除时不清 `thr_period` | `virq_test`（1） |
| EOI 重采样不过闸 | `virq_test`（4） |
| 表里角色改成 `HC_ROLE_ANY` | `hypercall_test`（2） |
| 去掉 1 s 上限 | `hypercall_test`（2） |
| EMPTY 目标也接受 | `hypercall_test`（2） |
| 目标可以是调用者自己 | `hypercall_test`（2） |
| `dm_lines_off` 不调 `virq_throttle_reset` | `vm_lifecycle_test`（3） |
| QEMU：窗口结束时不投挂起的线 | `test-qemu-throttle`：VM1 报 `marker C missing (held interrupt lost)` |
| QEMU：`virq_throttle` 不生效 | `test-qemu-throttle`：停顿检查与 C 阶段失败（B 阶段的次数上限这时仍通过——它单独区分不了，停顿检查才能） |

**已知缺口**：
1. HSM/DM 没有接这个调用（触发：DM 要按策略限流时，见“不做”）。
2. 没有 x86 的限流场景；x86 只有编译、host-test 与现有 `test-x86` 回归。
3. HV-022 没有阈值告警，计数也没有交给 Service VM；本票只提供执行手段。
4. 只在 QEMU TCG 上测过；真机（RK3588）上 kick 的代价与窗口精度没有测。
