# ARM：直通 SPI 换主前撤销旧 VM 的硬件 LR

日期：2026-12-25　状态：完成（fix `9487bbe0`、test `6b91dd61`）　Jira：HV-292

## 问题

Service VM 从运行中的 VM A 释放直通 SPI P 时，A 里已装入的 HW=1 LR（pINTID = P）不会被撤销。
P 随后绑给 VM B，A 仍能通过这条 LR 影响 B：

- EOImode=0 的 EOIR 由硬件直接停用 P，不陷入 EL2；
- DIR、ICPENDR / ICACTIVER、CPU_OFF 由 EL2 停用 P；
- 该 LR 为 Active 时写 ISPENDR，会让 B 收到多余中断，可反复触发。

`take()` 无锁读绑定，解绑之后仍可能新建这样的 LR。以上均来自代码分析，未实际观察到。

## 决定

D1. EL2 经 pINTID 的每个物理动作，先在 `pt_lock` 下核对该 VM 的绑定仍是这条线，不是则不动硬件。
D2. `vgic_flush` 开始时校验 HW LR：绑定已变的转为软件副本（丢弃 Pending，保留 Active）。
D3. 解绑记录旧主人与代次并 kick 其正在运行的 vCPU，不等待。把线 assign 给**另一个** VM 时，若旧主人仍有 vCPU
    未确认该代次，返回可重试的 EBUSY；重新绑给同一 VM 不受限。
D4. 不改 DM 使用的 hypercall 形式；调用方对 EBUSY 的处理在 RED 阶段核实，必要时补齐。
D5. 调用 assign / release 的 vCPU 在 hypercall 内、不持锁时先校验并确认自己的 LR（`ptdev_settle`：
    当前 vCPU 就地 `vgic_flush`，其余正在运行的 kick），否则 VM 释放自己的线再给出去会永远 EBUSY。
    旧主人的 vCPU 全为 OFF（或 ON_PENDING）即视为已确认；不是所在 pCPU 当前 vCPU 的也算（它下次装载时、
    guest 运行前会校验，期间 EL2 对其保存的 LR 只在 D1 下动作）。销毁（`ptdev_release_vm`）不留记录并清掉
    该 VM 以前留下的记录，所以销毁或重建的 VM 槽不会挡住后来者。重新绑给同一 VM 从不拒绝：
    - 同一 vINTID：旧 HW 副本仍是这条线、这个 VM 的，它的 EOI 停用的就是本 VM 的中断；新边沿挂在物理线上
      （hw_held，经 D1 核对仍通过），旧副本 EOI 后送达，相当于同一条线多一个边沿。
    - 不同 vINTID：旧副本在下一次 flush 时被 D2 转为软件副本；在此之前最多提前停用本 VM 自己的中断
      （电平线会再来一次），不影响其它 VM。

实现落点与理由：
- 判定（`drained`）放在通用 `ptdev.c`，在 `ptdev_lock` 下、owner claim 成功之后做，这样 hypercall 级
  host 测试能直接覆盖；arch 通过 `vm_arch_ptdev_unbind` 的返回值声明"可能还有硬件链接的副本"（arm64
  true，x86 false，x86 不记录、不受影响），通知用新钩子 `vm_arch_ptdev_settle`（模板方法式的 arch 钩子，
  沿用现有 vm_arch_* 形态）。代次 `pt_gen` 在 `struct vm`，确认 `pt_seen` 在 `struct vcpu`。
  `vm_arch_ptdev_unbind` 返回 true 是 arch 的承诺，`drained` 依赖它：vCPU 每次装载后、guest 运行前校验，
  且校验前在 `cur_vcpu` 写入之后有 SEQ_CST fence（arm64：`vgic_restore`）；OFF / ON_PENDING 的 vCPU 下次
  装载时 LR 为空；对已保存的副本，EL2 只在绑定仍是这条线时动物理线（D1）。这一点写在钩子声明处。
- 记录的寿命（评审 M1，2026-12-25）：`drained` 只做判断，不清记录；记录只在**另一个或同一个** VM 的 bind
  成功之后清掉。因此：
  - 从 A release 后 assign(A) 因虚拟线被占等原因失败，记录保留，随后 assign(B) 仍要等 A 确认
    （原实现在 owner claim 之后、virq_claim / bind 之前就清记录，B 会立即拿到线）。
  - assign(B) 判定已确认、但 B 的 virq_claim 或 bind 失败：记录保留，下一个 C 重新判定。判定为真后保持为真：
    `pt_seen` 只前进；当时不是当前 vCPU 的，下次装载时先校验；OFF / ON_PENDING 的装载时 LR 为空。
  - 记录在 A 重新持有这条线期间保留：线被 A 占着，别的 VM 过不了 owner claim；A 再 release 时写新代次，
    A 被销毁时 `ptdev_release_vm` 清掉。期间的 `ptdev_settle` 至多 kick A 中尚未确认旧代次的 vCPU，无害。
- settle 只 kick 尚未看到该代次的 vCPU（`vm_arch_ptdev_settle(m, gen)`，`pt_seen` 已追上的跳过），
  反复 assign 不会给实时 VM 带来多余的 kick。
- PCI 形式的 assign（`HC_PTDEV_PCI`）在同样情况下返回 EINVAL，不是 EBUSY（`pt_pci` 把所有失败映射为
  `VM_DEV_EINVAL`），已写在 `hypercall.h`。
- 内存序：解绑在 `pt_lock` 下写 `pt_phys = 0`，之后以 release 递增 `pt_gen`；`pt_check` 以 acquire 读
  `pt_gen`，之后才读绑定（包括其后的 `take()`）。"不是当前 vCPU 即放行"依赖 Dekker 配对：`drained` 读
  `cur_vcpu` 前、`vgic_restore` 读绑定前各有一个 SEQ_CST fence。配对成立的原因：release 对 `pt_gen` 的
  更新经 `ptdev_lock`（drop 与之后的 assign 依次持锁）happens-before `drained` 的 fence，因此在 SC 全序 S
  中排在它前面；fence 排在其后的装载必读到新代次。
- 软件副本：`vgic_lr_unlink` 清 HW 与 pINTID 字段（HW=0 时其中 bit 41 即 EOI 位），所以 guest 的 EOI
  只在 LR 内完成，不增加 EOIcount；它自己不请求维护中断，但有别的中断在等空槽时（flush 置了 UIE），这次 EOI
  腾出槽位照常会引起维护中断；DIR 陷入后看到 HW=0，不动物理线。同一 vINTID 的
  新 HW want 不会与旧的 Active 软件副本同槽，放置规则等它 EOI 后再放。
- 热路径：`vgic_flush` 每次多一次 LDAR 加比较；只有代次变化后才扫 LR1..3，不持锁。

验证的边界：kick → flush → 确认这条链只被间接看到。irqinj 场景里旧主人的 vCPU 总能立即响应 kick，
VM0 的 assign 一般不会真正拿到 EBUSY（其 1 s 重试窗口未被用到）；EBUSY 的判定由 host 测试（ptdev_test、
hypercall_test）直接覆盖，场景覆盖的是确认之后不再有旧副本作用到新主人。没有找到廉价、确定的办法让场景里的
vCPU 暂时收不到 kick（guest 无法屏蔽 EL2 的物理中断），也不为此加测试钩子。场景在 release 前检查 VM1 的
副本确实持有物理线（Active），每个情形结束前确定地等 VM1 结束自己的副本以及其 ISPENDR 留下的软件副本，
避免残留副本让下一个情形变成静默通过。

已知窄缺口见文末「最终做法」的最后一节。

放弃的方案：解绑同步等待（对方 pCPU 可能关中断等 `ptdev_lock` 或生命周期锁，会死锁）；只在 EL2 核对绑定
（挡不住硬件停用）；只允许从已暂停的 VM 释放（改变现有接口与测试）。

复用：代次加确认沿用现有的 kick / flush 路径，不引入新的抽象。

## 范围

不做：x86（按 VM 与虚拟中断号查表，无同类问题）；其它已知缺口。新发现的缺口只记录。

## 验证

RED：D 上 irqinj 场景。D：make test、test-linux、irqinj、soak、dm_tee；RK3588：同一场景与 Linux 回归，至多 2 次上电。

## 最终做法

fix `9487bbe0`，test `6b91dd61`，基于 develop `cd78c38d`。过程与数字见
[报告](../../reports/2026-12-25-arm-pt-lr-withdraw.md)；分析与 RED 在 `rk3588-gates/ptlr/red/`，门禁 `ptlr/gate/sum`，
上板 `ptlr/board/sum`，变异 `ptlr/green-rv/mutants/`。评审前的版本（fix `581b4036` / test `ea59794d`）的门禁在
`gate/history-581b4036/`。评审找到的一处（M1）：最初的 `drained` 在判定通过时就清掉记录，于是一次被拒的 assign(A)
会把记录抹掉，随后的 assign(B) 不再等 A 确认；现在只在 bind 成功之后清。

### 落点

| 决定 | 代码 |
|---|---|
| D1 | `vgic_v3_mmio.c` 新增 `vgicd_spi_hw(m, vintid, pintid, act)`：`pt_lock` 下核对 `pt_phys` 再调 `act`。`vgic_deactivate`（DIR）、`vgic_lr_clear_vcpu`（ICACTIVER / ICPENDR）、`vgic_cpu_off`、`vgic_flush` 交给物理 pending 四处改用它；为此 `vgic_lr_clear`、`vgic_lr_cpu_off` 交出的 `hw[]` / `hwact[]` 改成 `VGIC_LR_WANT(vINTID, pINTID)`。 |
| D2 | `vgic.c` 的 `pt_check`，在 `vgic_flush` 开头；`vgic_lr_place.c` 的 `vgic_lr_unlink`（纯函数，只有 Pending 的项整个清掉）。 |
| D3 | `ptdev.c`：按物理线的 `drain_vm[]` / `drain_gen[]`（`ptdev_lock` 下）；`drop` 在 unbind 返回 true 时记录；`drained` 只判定；`ptdev_assign` 回 `PTDEV_EBUSY`，bind 成功后清记录；`hc_ptdev_assign` 映射成 `HC_EBUSY`。`struct vm` 加 `pt_gen`，`struct vcpu` 加 `pt_seen`。 |
| D4 | 调用形式不变；`hypercall.h` 写明 EBUSY，以及 PCI 形式在同样情况下回 EINVAL。DM、hsm.ko 不改，ABI 不加 minor（ADR-0035 2026-12-25 修订）。 |
| D5 | `ptdev_settle(phys)`（不持锁，取记录的代次）→ 新钩子 `vm_arch_ptdev_settle(m, gen)` → arm64 `vgic_pt_settle`：跳过已看到 `gen` 的 vCPU，当前 vCPU 就地 flush，其余正在运行的发 kick。`hc_ptdev_release` 成功后、`hc_ptdev_assign`（非 PCI 分支）开头各调一次。 |

`vm_arch_ptdev_unbind` 从 `void` 改为 `bool`，返回 true 背后的承诺写在 `vm.h` 的钩子声明处；`ptdev_reset_vm` 忽略返回值
（vCPU 都已 OFF），`ptdev_release_vm` 不记录并清掉这个 VM 留下的记录。`vm.c` 里 unbind 的注释改写，不再有 "harmless"。

### 测试

- **QEMU / 板上场景**（irqinj，storm 之后）：六种情形，每种期望 `active=1 extra=0`，runner 汇总所有不符的情形。
  release 之前先确认 VM1 的副本确实让物理线 Active；每种情形结束前确定地等 VM1 结束自己的副本和它 ISPENDR 留下的
  软件副本，免得残留副本让下一种情形静默通过。地址和 INTID 从 board.h 取，新增 `BOARD_TEST_SPI`（QEMU 100，RK3588 476）。
- **host 测试**：`vgic_lr_place_test` 测 `vgic_lr_unlink`；`vgic_mmio_test` 测 `vgicd_spi_hw`；`ptdev_test` 测 `drained`
  （ON_PENDING、不在运行、绑回同一 VM、reset 不记录）；`hypercall_test` 经 hypercall 测 EBUSY、确认后成功、绑回同一 VM、
  旧主人不在运行、计数回绕、销毁后立刻给另一个 VM 不回 EBUSY。
- **变异**（`green-rv/mutants/`，变异树已删，下面按目录名对应）：`m0` 六种全失败，与 develop 相同；`mD2`（去掉 flush 时撤销
  链接）eoir 失败；`mD5`（去掉 settle）VM0 把线给 VM1 时一直拿不到（`FAIL wd assign VM1`）。

### 门禁

fix `9487bbe0`、test `6b91dd61`（`gate/sum`），全部通过：

| 项目 | 平台 | 结果 |
|---|---|---|
| `make host-test` | 本机，16 CPU | rc=0，98 行 PASS（hypercall 490 个断言）；`vgic_mmio_test` 在 16 / 2 / 1 CPU 上各 3 次 PASS |
| self-test、check 测试、vmx_controller、check-arch-boundary、check-offsets | 本机 | 通过 |
| RED | QEMU（D） | develop 的 hypervisor 配 `6b91dd61` 的场景（只加 `BOARD_TEST_SPI`）：2 次 rc=2，六种全失败 |
| `make test` ×2 | QEMU（D） | 都通过，各 58 行 `^ALL PASS`，4 行 forbidden-absent 和 1 行 quiescence FAIL 同基线 |
| `test-qemu-irqinj` ×10 | QEMU（D），与 soak 同时跑 | 都通过：storm 都是 4000/4000，六种情形 10 次都是 `active=1 extra=0` |
| `make test-linux` ×2 | QEMU（D） | 都通过，6 处中止步骤都干净；DM 输出与 develop 对比：EBUSY 0 次，`MSI only` 各 1 次（与 develop 相同），233 行 dm 输出，去掉数字后同一组消息 |
| `make test-soak` | QEMU（D） | `SOAK PASS seconds=1801 samples=30` |
| `optee-check dm_tee` | QEMU（D） | 通过 |
| x86 | QEMU（D） | `test-x86` svm 13 / vmx 11 行 PASS，与 develop 相同；`test-x86-linux` svm、vmx，`test-x86-dm` svm、vmx 都通过（dm 的 2 行 EBUSY 是门禁有意的重复 assign，以前就有）。x86 行为按设计不变：4 个 hypervisor 产物不同（通用代码改了），guest 产物去掉调试信息后相同 |

### RK3588

一次上电（`board/sum`），第一次在硬件上看到这个问题：

- **fix**：storm 4000/4000（vCPU0 4000 / vCPU1 0）；六种情形都是 `active=1 extra=0`；固件复位回到 U-Boot。
- **develop**（同一次上电，从 U-Boot 再启动，作对照）：storm 4000/4000（3974 / 26）；六种情形与 QEMU 上的 RED 一模一样：
  eoir、dir、icactiver、icpendr、cpu_off `active=0 extra=0`，ispendr `active=1 extra=1`；固件复位回到 U-Boot。
- **改路由写**（陷入往返，含 `vgic_flush`）：fix 1,468,608 次，最小 / 平均 / 最大 0.58 / 0.89 / 8.46 µs；develop 1,453,824 次，
  0.58 / 0.90 / 8.46 µs；都没有超过 10 µs 的。两者看不出差别。
- **Linux 回归**：两个 VM 都应答，SEA、网卡正常；stage 已还原。

### 已知缺口与验证的边界

1. **EBUSY 从没在场景里出现过**：旧主人的 vCPU 总能立刻响应 kick，判定只由 host 测试直接覆盖（见上面「验证的边界」）。
2. **D1 的四个调用点只有评审看过**；`vgicd_spi_hw` 本身有 host 测试。
3. **settle 跳过已确认 vCPU 的那一步没有测试。**
4. **SYSTEM_OFF 的窗口**：被 SYSTEM_OFF 扫为 OFF 的 vCPU，从 OFF 发布到 kick 落地之间（大约一次 IPI）guest 可能还在运行，
   `drained` 已经把它当作确认过。最坏是新主人一次中断被提前停用，旧 guest 掌握不了这个时机。
   2026-12-26 补：核实后不修：窗口约一次 IPI，正确的修法要每 vCPU 一个“已离开硬件”标志，代价超过收益；`drained()` 里加了 `shortcut:` 注释写明触发条件，见[中断状态缺口](2026-12-26-irq-state-gaps.md)第 5 项。
   2026-12-28 补：已修，见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md) R2。
5. **每次陷入的 DIR（EOImode=1）只要是直通 SPI 的就取一次全局 `pt_lock`**；EL1 上的 Linux 用 EOImode=0，不陷入，不受影响。
6. **PCI 形式的 assign** 在同样情况下回 EINVAL，DM 当作 "MSI only" 放弃 INTx：安全失败。只在运行中的 VM 被 hc release
   之后立刻经 PCI assign 时会遇到，DM 自己不这样做。
7. **板上 storm 几乎全落在 vCPU0**（fix 4000 / 0，develop 3974 / 26），板上的改路由压力主要在一个 vCPU 上。
8. `vgic.c` 的 `vgic_spi_state` 无锁读绑定，最坏漏 1 位 pending 状态（[owner spec](2026-12-25-arm-pt-spi-owner.md) 已知缺口第 2 条）。2026-12-26 补：漏读确实存在，属于已接受的“一次读可能滞后”，只改注释；跨 VM 的读法已关，见[中断状态缺口](2026-12-26-irq-state-gaps.md)第 2 项。
