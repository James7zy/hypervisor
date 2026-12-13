# ARM vITS：实现 INT 与 CLEAR 命令

## 背景与决定

vITS 的命令子集原本不含 INT（0x03）和 CLEAR（0x04）：`its_cmd` 的 `default` 分支把它们记进 `cmd_err` 跳过
（[vITS 设计](2026-12-04-hv021-vits-lpi-design.md) 第 8 条定为不支持，并列入后续缺口）。

Linux 会发 INT：`its_irq_set_irqchip_state(IRQCHIP_STATE_PENDING)` 发 INT 或 CLEAR，
`its_irq_retrigger` 也走这条路。genirq 在中断重新使能、或丢失的边沿中断需要补发时调用 retrigger。
所以 guest 里一个本该补发的 LPI 会被悄悄丢掉。KVM 的 vITS 实现了这两条命令
（`vgic_its_cmd_handle_int` 走 `vgic_its_trigger_msi`，`vgic_its_cmd_handle_clear` 清 `pending_latch`）。

决定（2026-12-12）：
- 按 KVM 的语义实现 INT 和 CLEAR；
- 补 host 测试，smmu 场景加端到端检查。

时间盒：半天。属于 epic HV-3。

## 设计

- **INT**：做的事和一次同 (DeviceID, EventID) 的 MSI（`vits_inject_msi`）相同。
  - 事件必须已映射，collection 必须指向本 VM 的 vCPU，目标 redistributor 必须打开了 EnableLPIs；否则计入 `cmd_err`。
  - 在 vITS 锁内，于目标 vCPU 的 `spi_lock` 下置它 `lpi_pend` 里的位。这样同一次 CWRITER 推进里，后面的 CLEAR 能看到它。
  - 放开 vITS 锁之后，再对这些 vCPU 做 flush（`vgic_vm_reprio`，只传 INT 命中的 vCPU 掩码）和 `sched_wake`。
    这与 `vgic_inject_spi` 对 MSI 做的一样，只是不再重复置位。
  - 不在命令里直接调 `vgic_inject_spi` 有两个原因。一是它会在锁外再置一次位，同一批里的 CLEAR 会被抵消。
    二是目标 vCPU 在别的 pCPU 上可能已经取走并 EOI 了这个 LPI，再置一次就成了第二次投递。
- **CLEAR**：事件必须已映射且 LPI 合法，然后清掉所有 vCPU 上该 LPI 的 pending 位（复用 DISCARD 的 `lpi_unpend`），ITE 不动。
  已经放进 list register 的副本留在那里，当作已投递。KVM 也一样：CLEAR 只清 `pending_latch`，不收回 LR。

设计模式：不引入新结构。INT 复用 MOVI / INV 已有的"锁内记下、锁外处理"出参（`refill`、`moved`），这里加一个
vCPU 掩码 `woken`；CLEAR 复用 `lpi_unpend`。

## 验证

- host 测试 `tests/host/vits_test.c`（ASan/UBSan）：
  - INT 只在目标 vCPU 上置位，flush 掩码只含它，在锁外唤醒它；CLEAR 清掉它，也清掉经 MSI 置的位；
  - 没有 EnableLPIs、collection 未映射、事件未映射时，INT 和 CLEAR 都被拒，不置位、不唤醒；
  - 同一次 CWRITER 推进里先 INT 后 CLEAR，最后什么也不 pending；
  - 随机部分的命令集加入 INT 和 CLEAR，检查唤醒总在锁外发生，且唤醒次数超过 200。
- smmu 场景（`test-qemu-smmu`，桥接变体同一份代码）第 4 步末尾：
  - edu 的事件 0 此时映射在 vCPU1 上，INT 后 LPI 8192 必须在 vCPU1 上被取走（不经 MSI）；
  - MOVI 回 vCPU0 后，一次 CWRITER 推进里 INT 后跟 CLEAR，50 ms 内不能取到；
  - 再发一次 INT 必须在 vCPU0 上取到。
  - INT+CLEAR 放在 vCPU0 上做，是因为写 CWRITER 的正是它，它在 EL2 处理这次写入时，没有别的路径能把 LPI 放进它的
    list register。放在 vCPU1 上，它的时间片 tick 可能在 INT 和 CLEAR 之间 flush，偶发失败（评审发现）。
  - 随机部分的命令集也加入 INT 和 CLEAR。
- 变异：
  - host 9 个，全部 FAIL：INT 记错、不查 EnableLPIs、不唤醒、flush 全部 vCPU、不 flush、CLEAR 不清、CLEAR 不查
    LPI 合法性（ASan 抓到越界）、唤醒错 vCPU、INT 不置位；
  - QEMU：换回原 vITS 后 smmu 场景在检查 K（INT）FAIL；CLEAR 改成空操作后在检查 L（INT+CLEAR）FAIL。

## 不做

- MOVALL（Linux 不发）。
- CLEAR 不收回已在 list register 里的副本（同 KVM）。
- 直通事件的 CLEAR 不清物理 ITS 上的 pending 状态：之后到达的物理 LPI 照常注入，与设备在 CLEAR 之后又发了一次 MSI 没有区别。
- 命令出错时 stall 队列并置 `GITS_CREADR.Stalled`（仍是跳过并计数）。
