# HV-042/ARM-b：arm64 软件电平线的 EOI 重采样

**状态**：已完成（2026-12-03）。关卡① 与关卡② 均由架构师批准。
**Linear**：H-243（HV-Extended）。**架构覆盖**：ARM；通用层加一个标志，x86 不受影响。
**排期决定**（2026-12-03，架构师）：HV-Extended 的建议顺序到 XL-007 为止，XL-007 要真板，属于用户操作。按 Intel-Core 阻塞期的规则，先取已交付线上的缺陷，这张就是：arm64 上 DM 拉高的电平线只投递一次。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。

## 现状

- 通用层（ADR-0033）已经有电平重采样：guest EOI 后 arch 调 `virq_eoi`，线仍拉高就再投一次。x86 的 vIOAPIC 经 EOI 广播调用它。
- arm64 从来不调 `virq_eoi`。`HC_VM_IRQLINE` 的 HIGH 在 arm64 上等于一次上升沿，`hc_vm_irqline` 上有 `ponytail:` 注释。
- 直通线（HW=1）不受影响：guest 的 deactivate 经硬件链接直接到物理 SPI，每次物理中断都会经 `ptdev_irq` 重新拉高。

## 决定

1. **通用层只加一个标志** `VIRQ_RAISE_RESAMPLE`（`virq.h`），经 `vcpu_arch_virq_raise` 的 `flags` 传下去，表示“这次投递的 guest EOI 要报回 `virq_eoi`”。只有软件电平线带它（`virq_set_level` 的非 PTDEV 线，以及 `virq_eoi` 里的再投），边沿线和直通线都是 0。x86 忽略它：vIOAPIC 本来就对每条电平 RTE 报 EOI。
2. **arm64 按 VM 记一张位图** `vgicd.resample[]`（每个 INTID 一位，原子操作）：
   - `vcpu_arch_virq_raise` 收到标志就置位，并且在置 pending 之前做，所以放 LR 的那次 flush 一定看得到；
   - 放 VM 里而不是 vCPU 里：guest 改 IROUTER 时 pending 位会从一个 vCPU 搬到另一个，线还是同一个 VM 的。
3. **`vgic_flush` 里两步**（都是 `vgic_lr_place.c` 里的纯函数，host 可测）：
   - 放置前 `vgic_lr_completed`：找出 guest 已经 deactivate 的 SW 槽（State 0、EOI 位置位），如果这条线在位图里，就原子地取走这一位、记下 vINTID。原子取位保证一次完成只报一次；
   - 放置后 `vgic_lr_mark_resample`：位图里的线所在的 SW 槽一律置 EOI 位。这样 guest deactivate 时会立即来维护中断，不必等下一次退出。`vgic_lr_place` 原来只在“有剩余待放”时置 EOI，这一步在它之后补上。
4. **报回在 flush 末尾、所有锁之外**：对记下的 vINTID 调 `virq_eoi`。线仍高就再投，再投经 `vgic_inject_spi` 会重入一次 flush；外层 flush 已经改写了所有报回的槽，内层找不到新的完成，所以只嵌套一层。flush 原本就会在末尾调 `sched_wake`，各个调用点都不持锁（ADR-0033 的锁序：virq → arch → virq 不会出现）。
5. **阻塞前先 flush 一次**（关卡② 审查 m1）：`vcpu_arch_block` 开头调 `vgic_flush`。guest 刚 deactivate 一条电平线、维护中断还没进来，就发了 CPU_SUSPEND；如果不先 flush，调度器换上同 pCPU 的另一个 vCPU 时，`vgic_restore` 会把这次完成埋进本 vCPU 的影子里，线仍高也不会再有上升沿来唤醒它。先 flush 就会报回；线仍高则再投，再投里的 `sched_wake` 把刚阻塞的 vCPU 唤醒。

与 ADR-0033 钩子契约的关系：契约里写的是 `vcpu_arch_virq_sync`（退出后读回 LR）。arm64 没有单独的 sync 钩子，读回在 `vgic_flush` 里做，flush 在维护中断、注入、kick 和 resume 时都会跑，覆盖了退出后这个时机。

GoF 对照：`virq_eoi` 本来就是 ADR-0033 定下的 Observer 最小形态（arch → 通用的单一回调），本票只是让 arm64 接上，没有新模式。标志位走已有的 `flags` 参数，没有新增钩子。

### 不做

- **CPU_OFF 后重新上线的 vCPU**：`vgic_init` 会清空 LR，如果此时 LR 里正有一条电平线没完成，这次完成就丢了，线一直拉高也不会再投。重新上线的 vCPU 是全新的上下文，guest 驱动会重新初始化设备，和一个 PE 掉电时一样。代码里不额外处理。
- **DM 电平线的所有权释放**：沿用 `virq_pulse` 的 `ponytail:`（随 VM 生命周期）。
- **直通线**：HW=1，不经本路径。
- **guest 写 `GICD_ICPENDR` 清掉一条仍拉高的电平线**（审查 m2）：pending 被清，没有 LR，也就没有完成可报，线保持 `asserted`，要等 DM 拉低再拉高才会再投。真 GIC 上仍拉高的电平 SPI 清不掉 pending。Linux 不对仍在拉高的电平线写 ICPENDR，记为已知缺口；需要时在 ICPENDR 的锁外处理里对带 resample 位的线补调 `virq_eoi`。
- **位图在 VM reset 和 `virq_release` 时不清**（审查 m3）：只在 create / restart 时随 `vgic_vm_init` 清零。残留的位无害：`virq_eoi` 在锁内重新读 `level`、`asserted`、`owner`，代价只是多一次维护中断和一次空的 `virq_eoi`。

## 验证

- **host**：
  - `virq_test`：电平线的首次投递和 EOI 后的再投带 `VIRQ_RAISE_RESAMPLE`，边沿线和直通线不带；
  - `vgic_lr_place_test`：放置后只有位图里的 SW 槽带 EOI，HW 槽不动；完成只报一次（位被取走）；没有 EOI 位的空槽、仍在 pending/active 的槽都不算完成。
- **QEMU `test-qemu-irqinj`** 新增一段：VM0 用 `HC_VM_IRQLINE` 把 VM1 的 46 号线拉高 100 ms 再拉低。VM1 必须至少收到 3 次（边沿语义只有 1 次），然后连续 200 ms 计数不变。它不检查“拉低后一次都不投”：拉低后多投几次再停下的错误抓不到，这一条由 host 的 `virq_test`（拉低后 EOI 不再投）覆盖。
  - VM0 拉低后等 600 ms 再打印自己的标记行：两个 VM 共用控制台，同时打印会把两行搅在一起（第一次完整 `make test` 就因此失败过一次）。
  - 线一直拉高时，VM1 每次从处理函数返回都会立刻再进处理函数，主循环跑不动，所以 VM1 的两行都在拉低之后才打印。这正是电平线一直拉高时的行为。
- **变异**：
  - 不调 `virq_eoi`：门禁失败（`level resampled` 缺失）；
  - 不给 SW 槽置 EOI 位：同上（没有维护中断，也就检测不到完成）；
  - `virq_eoi` 不看线是否还高：同上（线拉低后仍在投，VM1 主循环一直跑不动）。
- **既有门禁**：`make host-test`、`make test`、`make test-linux`、`make test-x86` 全部通过。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 通过；`virq_test` 与 `vgic_lr_place_test` 新增的断言见上 |
| `make test`（4 项静态检查 + 34 个 QEMU 场景） | 通过（`test-qemu-irqinj` 单独连跑 5 次也全部通过） |
| `make test-linux` | 通过 |
| release Linux 冒烟 | 通过（0 行 hypervisor 日志，`REL_SMOKE_42` 回显） |
| `make test-x86` | 通过（9 个场景） |
| 变异：不调 `virq_eoi` / 不置 EOI 位 / `virq_eoi` 不看线高低 | 三个都让 `test-qemu-irqinj` 失败 |

第一次完整 `make test` 时 `irqinj` 失败过一次：两个 VM 的标记行在共用控制台上搅在一起，与本票的逻辑无关。VM0 改为等 600 ms 再打印后，单独连跑 5 次和随后的完整 `make test` 都通过。

**关卡② 审查**：独立审查子代理只读审查，没有阻断项。审查确认了 LR 语义、各个 flush 调用点不持锁、内存序，以及直通线和 x86 不受影响。处理如下：
1. Major：spec 在门禁跑完之前就写了“全部通过”。已改，结果以本节为准。
2. m1：vCPU 发 CPU_SUSPEND 时，刚完成的电平线可能被埋进影子。已修：阻塞前先 flush 一次（决定第 5 条）。
3. m2（ICPENDR 清掉仍拉高的电平线）、m3（位图在 reset / release 时不清）：写进“不做”。
4. m4：用例只检查“拉低后安静下来”，不检查“拉低后一次都不投”。已把注释改准，并在验证里写明由 host 测试覆盖。
5. Nit：flush 头注释写明不得持锁、只嵌套一层；维护中断的注释补上电平线；current-architecture 改为“任何一次 flush”。

改动之后重跑了 `make host-test`，以及 `irqinj`、`psci`、`traps`、`xvm2`、`pause-timer`、`wfi`，然后又跑了一遍完整门禁（上表就是这一遍的结果）。
