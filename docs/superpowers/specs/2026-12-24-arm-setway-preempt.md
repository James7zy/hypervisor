# ARM：按组/路清缓存期间让出 pCPU

状态：完成（2026-12-24，fix `31496a63`、test `eac53e52`）。Jira：HV-1。报告：[ARM：共享 pCPU 上 guest 的 set/way 清理分段完成](../../reports/2026-12-24-arm-setway-preempt.md)。
来源：stage2.c `stage2_clean_ram` 的 `ponytail:` 注释；2026-12-09-arm-setway-trap.md 的已知缺口「陷入的 pCPU 不让出」。

## 问题

guest 执行 DC ISW/CSW/CISW 或开关缓存时，EL2 按 VA 清完该 VM 的全部 RAM 才返回，期间不调度。
同一 pCPU 上的其他 VM 停这么久（~~TCG 上约 1 s / 256 MB~~ 2026-12-24 补：实测 43 ms / 256 MB，见下面「决定」；真机未知），guest 可以反复触发，等于用一条指令占住共享的 pCPU。

## 要回答

1. 实测：D 上一次 clean 对同 pCPU 另一个 VM 的最大停顿；guest 循环触发时另一个 VM 还剩多少 CPU。期间中断是否屏蔽、10 ms 时间片是否失效。
2. guest 最快能多频繁地触发一次整 VM 的 clean（TVM 状态机：setway.c）。
3. 语义：分段后，guest 在 clean 完成前不能继续执行那条指令；其他 vCPU 仍在跑，与今天相同。
4. KVM 的做法（`kvm_set_way_flush`、`stage2_flush_vm` 的 cond_resched）。

## 倾向的做法

~~每清一段（2 MB）检查是否需要让出，需要时走现有的让出路径，再从断点继续。~~ 2026-12-24 补：EL2 里没有能让出的路径（每个 pCPU 一个 EL2 栈），改为每段回到 guest，见 D1。vCPU 期间可能被停止、暂停、VM 被重置或销毁：断点作废，不能访问已回收的页表或内存。
不新增线程或工作队列。

## 验证

QEMU 门禁（TCG 上停顿明显，可直接断言）加 RK3588（最多上电 2 次，量真机上的停顿）。时间盒 1 天。

## 决定（2026-12-24，RED 002d2a41 之后）

D 实测（TCG）：256 MB 一次 43 ms，1 GB 约 173 ms，中断全程屏蔽；`stage2.c` 注释里的「1 s / 256 MB」是错的。guest 反复触发时，同 pCPU 的邻居只分到 5.5%–18.8%（公平值 50%）。目标 CPU 都没有 FWB，躲不开。Linux 自己不发 set/way，触发者是固件、裸机或恶意内核。

- **D1**：每次陷入最多清 2 MB，不前进 ELR，返回 guest 后同一条指令再次陷入，从 vCPU 的游标继续。两段之间中断、抢占、暂停、停止照常。不在 EL2 循环里让出：每个 pCPU 只有一个 EL2 栈。
- ~~**D2**：清理未完成时返回 guest，屏蔽它的 PSTATE.I/F/A，原值存在游标里，下一次陷入先恢复。guest 的中断处理程序因此不会在两段之间运行，对 guest 仍是一条指令。否则：已清的行可能被处理程序重新弄脏，随后关缓存读到旧数据；或者处理程序切换到别的上下文，在同一 PC 接着用别人的游标。~~（已被下面的「方案替换」取代）
- ~~**D3**：恢复 PSTATE 放在同步退出的共同入口，两段之间的其他退出（例如取指 abort）看到的也是原值。~~（已被下面的「方案替换」取代）
- **D4**：SCTLR_EL1 的写和 TVM 位的变化都在清完之后才生效，与今天的顺序相同。
- **D5**：游标在 CPU_ON、reset、destroy、create 时作废；暂停保留。每段在表锁下重新走页表，不缓存 PA。
- **D6**：删掉错误的注释。guest 清自己内存花的时间算自己的时间片，不另设限额。
- **不做**：x86 WBINVD（只记录现状）。

RK3588（最多上电 2 次）：量 A55 上一次清理的时间、最长一段、邻居的间隔；再跑 Linux 全流程回归。

## 审查后修订（2026-12-24）

- ~~**D3 修正**：guest 可能在被屏蔽期间、于同一条指令上直接进入自己的 EL1 异常（Stage-1 取指 abort、硬件断点），这时 SPSR_EL1 里是屏蔽后的值，EL2 看不到。所以：~~（已被下面的「方案替换」取代，下面几条同样作废）
  - ~~退出的 PC 等于游标的 PC：恢复 PSTATE。同一条 set/way 陷入则继续清，其他退出则清理从头再来。~~
  - ~~退出在别的 PC（guest 的异常处理程序里）：不动它的 PSTATE；清理进度作废，但保留「原值」，等 guest 回到那条指令再次陷入时恢复。~~
  - ~~回到那条指令时 A/I/F 不是全屏蔽，说明不是当初那次：丢弃原值，按现值走。~~
  - ~~已知限制（写 `shortcut:` 注释）：guest 从那次异常再也不返回，之后又在中断全屏蔽时执行同一地址的指令，会被还原成旧的原值。~~
- **D4 说明**：与之前的差别是 SCTLR_EL1 现在在清理之后写，之前是先写再清；对 guest 效果相同，两段之间它只重复同一条 `msr`。

## 方案替换（2026-12-24，取代 D2、D3 与「审查后修订」的 D3 修正）

- **D2'**：清理未完成时不改 guest 的 PSTATE，改为在返回 guest 时让虚拟 CPU 接口不送中断（`ICH_HCR_EL2.En = 0`）。guest 看不到任何变化，没有原值要保存或恢复，SPSR_EL1 也不会泄漏屏蔽后的值。
- **D3'**：只在「有未完成的清理，且返回的 PC 正是那条指令」时关；其他任何退出（同步或中断）后 PC 不同，就恢复送中断，并让那次清理作废。因此 guest 自己的 EL1 异常处理程序最多晚到下一次退出才收到中断（10 ms tick 保证有上限）。
  > 2026-12-24 补：实时 vCPU 没有 tick，那里没有这个上限；代码里 `setway_void` 上方的 `shortcut:` 注释写明了。
- **依据**：hypervisor 只经列表寄存器注入 vIRQ / vFIQ，不用 HCR_EL2.VI/VF/VSE。
- 否决 PSTATE 方案的原因：要跟踪「被屏蔽时的地址」和原值，处理程序嵌套时仍有两个已知限制。

## 最终做法（2026-12-24）

按 D1、D2'、D3'、D4–D6 实现。

- `stage2_clean_ram(m, ipa, &done)` 一次最多清 2 MB 有内容的 RAM，返回下一段的 IPA，清完返回 0；有 FWB 时直接返回 0，第一段就完成。
- 游标 `struct setway_clean { pc, ipa, done, act }` 在 `vcpu_arch.sw`；头文件从 `vmexit/setway.h` 移到 `include/arch/setway.h`，照 `<arch/vdebug.h>` 的先例，逻辑仍在 asm-free、有 host 测试的 `setway.c`：`setway_begin`、`setway_advance`、`setway_void`。
- `setway_apply` 返回这条指令完成了没有，并按结果调 `vgic_deliver(v, fin)`；没完成就不 `guest_skip_insn`，`tvm_write` 也不写 SCTLR_EL1。完成时才打印 `cleaned N KB`、改 TVM。
- D2'：`vgic_deliver` 改 vCPU 的 `ich_hcr_el2` 影子与 ICH_HCR_EL2 的 En 位；所有写这个寄存器的地方都抄影子，所以切换前后保持。
- D3'：`setway_void` 在 `handle_exit` 开头（同步退出）和 `handle_irq_exit`（`irq_handler_asm.S` 在 `el2_irq_handler` 之前调用，IRQ 退出）里检查：PC 不是那条指令就作废清理、打开送达。
- D5：CPU_ON（`vpsci.c`）、`vcpu_arch_reset`（VM 创建与重启）、`vcpu_arch_destroy` 清零游标，下一次加载 `vgic_init` 重新打开 En。次级 vCPU 只在 CPU_ON 之后运行，所以创建时不需要另清。
- D6：删掉了 `stage2.c` 里「1 s / 256 MB」的 `ponytail:` 注释。新的已知限制写在 `setway_void` 上方的 `shortcut:` 注释里。
- `vcpu.state`、`vcpu.launched` 的偏移后移 0x20（`check_offsets_target.c`）。
- 选用的模式：沿用 `<arch/vdebug.h>` 的“vCPU 内状态 + asm-free 逻辑”分法，送达开关复用 vGIC 已有的 ICH_HCR_EL2 影子；没有新增线程、工作队列或间接层。

门禁与 RK3588 结果见报告。
