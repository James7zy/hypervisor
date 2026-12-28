# ARM：直通 SPI 换主前撤销旧 VM 的硬件 LR

> 日期：2026-12-25。关联：HV-292。设计见 [spec](../superpowers/specs/2026-12-25-arm-pt-lr-withdraw.md)；
> 分析与 RED 见 `hv-artifacts/rk3588-gates/ptlr/red/`（`analysis.md`、`scope.md`、`logs/`）。
> fix `9487bbe0`，test `6b91dd61`，基于 develop `cd78c38d`。门禁 `ptlr/gate/sum`，上板 `ptlr/board/sum`。

## 问题

直通 SPI P 投给 VM A 时，A 的 vCPU 拿到的是一条 HW=1 的 LR：它里面记着物理 INTID P，guest 结束这次中断时，
GIC 按这个 pINTID 直接去 deactivate 物理线。Service VM 可以在 A 运行时把 P 释放、再绑给 VM B。释放只关掉物理线、
清掉绑定，不撤回 A 已经装进 LR 的副本。于是 P 到了 B 手里以后，A 仍能通过旧 LR 动到它：

- A 结束旧副本（EOImode=0 的 EOI，硬件直接做，不陷入 EL2），等于替 B 结束了 B 正在处理的中断；
- A 写 DIR、ICACTIVER、ICPENDR 或调 CPU_OFF，EL2 按旧 LR 的 pINTID 代做，效果相同；
- 旧副本 Active 时 A 写 ISPENDR，EL2 把它交给物理线 pending，B 多收一次中断，A 可以反复这样做。

线绑给另一个 VM 之前这些都无害：释放已经关了线、清了 active，bind 时 `gic_spi_config` 清掉残留的 pending。

## 修复前在 QEMU 上复现的六种情形

irqinj 场景在 storm 之后加了一段（test 提交）：VM1 持有线的副本（vCPU1 在 handler 里 ack 后不 EOI；ICPENDR 情形是
vCPU0 屏蔽中断，副本只在 LR 里 pending）；VM0 释放这条线，绑给自己的线 48，置 pending，ack 后同样不 EOI；
然后 VM1 对旧副本做一种动作。VM0 再读 P 的 active 位（`active`），EOI 自己的副本后等 200 ms，数又来了几个（`extra`）。
期望每种情形都是 `active=1 extra=0`。release 之前场景先确认 VM1 的副本确实让物理线 Active；每种情形结束前确定地等
VM1 结束自己的副本和它 ISPENDR 留下的软件副本，免得残留副本让下一种情形静默通过。

QEMU 上 develop 跑了两次（`red/logs/`；门禁时又用 develop 的 hypervisor 配最终场景跑了两次，`gate/red-irqinj-*.log`）。
RK3588 上 develop 与 fix 在同一次上电里各跑一次，这是第一次在硬件上看到这个问题。修复后 QEMU 跑了 10 次。结果都一样：

| 情形 | VM1 的动作 | 经过的路径 | 修复前（QEMU 与 RK3588 相同） | 修复后（QEMU ×10、RK3588） |
|---|---|---|---|---|
| eoir | EOImode=0 写 EOIR | 硬件按 pINTID 停用 | `active=0 extra=0` | `active=1 extra=0` |
| dir | EOImode=1，先 EOIR 再写 DIR | TC 陷入 → `vgic_deactivate` → `gic_deactivate` | `active=0 extra=0` | `active=1 extra=0` |
| icactiver | 写 GICD_ICACTIVER(45) | `vgic_lr_clear_vcpu` → `gic_spi_clear_active` | `active=0 extra=0` | `active=1 extra=0` |
| ispendr | 副本 Active 时写 GICD_ISPENDR(45) | `vgic_flush` → `gic_spi_set_pending` | `active=1 extra=1` | `active=1 extra=0` |
| icpendr | 副本 pending、未 ack 时写 GICD_ICPENDR(45) | `vgic_lr_clear_vcpu`（LR 清空）→ `gic_spi_clear_active` | `active=0 extra=0` | `active=1 extra=0` |
| cpu_off | 持有副本时调 PSCI CPU_OFF | `vgic_cpu_off` → `gic_spi_clear_active` | `active=0 extra=0` | `active=1 extra=0` |

ispendr 一行读到 `active=1`，本身就是对照：VM1 不停用这条线时，测量读到的是 1。

## 修复

三处配合（spec 的 D1–D3，D5 是 D3 能落地的前提）：

1. **EL2 代做的物理动作先核对绑定**（`vgicd_spi_hw`）：DIR、ICACTIVER / ICPENDR、CPU_OFF、交给物理 pending 这四处，
   在 `pt_lock` 下确认该 VM 的这个 vINTID 仍绑着这个 pINTID 才动硬件。它管的是链接还没撤的那段时间，包括 EL2 对一个
   不在运行的 vCPU 保存下来的 LR 代做的动作（这样的 vCPU 不用确认就放行，见第 3 点）。
2. **flush 时撤销链接**（`pt_check`）：每次释放让旧主人的 `pt_gen` 加 1；`vgic_flush` 开始时发现 `pt_gen` 变了，就扫 LR1..3，
   绑定已变的 HW 项改成软件副本（`vgic_lr_unlink`：保留 Active，丢掉 Pending、HW 位和 pINTID，pINTID 一清 EOI 位也清了；
   只有 Pending 的项整个清掉，那个 pending 本来就是物理线的），
   再把看到的 `pt_gen` 记进 `pt_seen`，算作这个 vCPU 的确认。软件副本的 EOI 只在 LR 里完成，不碰物理线；它自己不请求维护
   中断，只有别的中断在等空槽时，腾出槽位才照常引起一次。
   硬件直接做的 EOI（eoir）EL2 看不到，只能靠这一步在线给出去之前撤掉链接。
3. **换主前等确认**（`ptdev.c` 的 `drained`）：把线 assign 给**另一个** VM 时，旧主人还有 vCPU 是所在 pCPU 的当前 vCPU、
   又没有确认这次释放，就回可重试的 `HC_EBUSY`。OFF、ON_PENDING、不是当前 vCPU 的都算已确认：它们下次装载时、guest 运行前
   会先校验。绑回同一个 VM 从不拒绝。release 和 assign 在 hypercall 里不持锁时先 `ptdev_settle`：调用者自己的 vCPU 就地
   `vgic_flush`，旧主人其余正在运行、还没看到这次代次的 vCPU 发 kick（已确认的跳过），所以 VM 释放自己的线再给出去也不会
   一直 EBUSY。记录只在线 bind 成功之后才清；评审前的版本在判定通过时就清，一次被拒的 assign 会抹掉它。

```mermaid
sequenceDiagram
    participant S as Service VM（VM0）
    participant P as ptdev.c（ptdev_lock）
    participant A as 旧主人 VM1 的 vCPU1<br/>（另一个 pCPU，LR 里有 HW=1 的 P）
    participant G as 物理 GICD
    S->>P: HC_PTDEV_RELEASE(VM1, P)
    P->>G: vgicd_spi_unbind：清 pt_phys，关 P
    P->>P: 记 drain_vm[P] = VM1，VM1.pt_gen 加 1（release）
    S->>A: ptdev_settle：kick 正在运行的 vCPU
    S->>P: HC_PTDEV_ASSIGN(VM0, P → 48)
    P-->>S: HC_EBUSY（vCPU1 是当前 vCPU，pt_seen 还是旧值）
    Note over S,P: 场景里 kick 总是先到，这一步只在 host 测试里出现过
    A->>A: kick 处理 → vgic_flush → pt_check：<br/>pt_gen 变了，HW 项改成软件副本，pt_seen = pt_gen
    S->>P: 重试 HC_PTDEV_ASSIGN
    P->>G: drained 通过，vgicd_spi_bind(VM0, 48, P)
    P->>P: bind 成功，清掉 drain_vm[P]
    P-->>S: HC_OK
    A->>A: guest EOI：只结束 LR 里的软件副本
```

`ptdev_release_vm`（销毁）不留记录，还清掉这个 VM 以前留下的记录：销毁时 vCPU 在生命周期锁放开前全部变成 OFF，
所以 DM 把线立刻 assign 给下一个 VM 不会遇到 EBUSY。按 RED 范围分析（`scope.md` 第 3 节），DM 只在 VM 处于 CREATED 时
assign，拿到的线要么没绑过、要么来自已销毁的 VM，hsm.ko 和 DM 都不用加重试，门禁镜像不变。

## 修复前后

| 项目 | 修复前 | 修复后 |
|---|---|---|
| 释放后旧 VM 的 HW=1 LR | 留着，pINTID 仍指向 P | 下一次 flush 改成软件副本 |
| EL2 按旧 LR 动物理线 | 直接动，不看绑定 | `pt_lock` 下核对绑定，不符不动 |
| 旧 VM 的 EOI（硬件） | 停用 P，不管 P 现在是谁的 | P 给出去之前链接已撤，只结束虚拟中断 |
| assign 给另一个 VM | 立即成功 | 旧主人正在运行的 vCPU 确认之前回 `HC_EBUSY` |
| 绑回同一个 VM、销毁后 assign | 立即成功 | 不变 |
| `vm_arch_ptdev_unbind` | `void` | `bool`：VM 可能还持有硬件链接的副本（arm64 true，x86 false） |
| 新钩子 | — | `vm_arch_ptdev_settle(m, gen)`（arm64 `vgic_pt_settle`，x86 空） |
| PCI 形式的 assign，同样情况 | 立即成功 | 回 EINVAL（DM 放弃 INTx，安全失败） |

## 热路径的代价

- `vgic_flush`：每次多一次 acquire 读 `pt_gen` 加一次比较；只有释放之后才扫 LR1..3，不取锁。
- `vgic_restore`：多一个 SEQ_CST fence（与 `drained` 的 fence 配对，见 spec）。
- 陷入的 DIR（EOImode=1）、ICACTIVER / ICPENDR 清掉 HW 副本、CPU_OFF、HW 副本 Active 时交给物理 pending：
  每次多取放一次全局 `pt_lock`。EL1 上的 Linux 用 EOImode=0，EOI 不陷入，不受影响。
- 释放：旧主人每个正在运行、还没确认的 vCPU 多一次 kick 退出。

板上同一次上电里量的改路由写（陷入往返，含 `vgic_flush`，24 MHz 计数）：

| 版本 | 写次数 | 最小 / 平均 / 最大 | 超过 10 µs |
|---|---|---|---|
| fix `9487bbe0` | 1,468,608 | 0.58 / 0.89 / 8.46 µs（14 / 21.37 / 203 tick） | 0 |
| develop `cd78c38d` | 1,453,824 | 0.58 / 0.90 / 8.46 µs（14 / 21.66 / 203 tick） | 0 |

两者看不出差别。QEMU 上的一对对照（TCG，各跑 1 次，噪声大）平均 fix 292.20、develop 256.32 tick，不作结论。

## 门禁

fix `9487bbe0`、test `6b91dd61`，全部通过，明细见 [spec](../superpowers/specs/2026-12-25-arm-pt-lr-withdraw.md) 的「门禁」：

- arm64（D）：`make test` ×2、`test-linux` ×2（6 处中止步骤都干净）、irqinj ×10（与 soak 同时跑，storm 都是 4000/4000，
  六种情形 10 次都通过）、soak 30 分钟、dm_tee。test-linux 里 DM 的输出与 develop 相同：EBUSY 0 次，`MSI only` 各 1 次，
  和 develop 一样。
- x86（D）：`test-x86` svm 13 / vmx 11 行 PASS，与 develop 相同；`test-x86-linux`、`test-x86-dm` 在 svm 和 vmx 上都通过。
  x86 的行为按设计不变：unbind 返回 false，不留记录，settle 是空的。
- 本机：host-test 98 行 PASS，`vgic_mmio_test` 在 16 / 2 / 1 CPU 上各 3 次 PASS，静态检查通过。
- 变异（`green-rv/mutants/`，按目录名）：`m0` 六种全失败；`mD2`（去掉 flush 时撤销链接）eoir 失败；`mD5`（去掉 settle）
  VM0 一直拿不到线。

## RK3588

一次上电，三次启动（`board/sum`）：

1. **fix**：storm 4000/4000（vCPU0 4000 / vCPU1 0），六种情形都是 `active=1 extra=0`，固件复位回到 U-Boot。
2. **develop**（从 U-Boot 再启动，不断电，作对照）：storm 4000/4000（3974 / 26），六种情形与 QEMU 的 RED 一样
   （五种 `active=0`，ispendr `extra=1`），固件复位回到 U-Boot。
3. **Linux 回归**：两个 VM 都应答，SEA、网卡正常；stage 已还原，板子回到正常启动。

板上的 storm 几乎全落在 vCPU0 上。

## 已知缺口与验证的边界

- **EBUSY 从没在场景里出现过**：旧主人的 vCPU 总能立刻响应 kick，判定只由 host 测试覆盖；guest 屏蔽不了 EL2 的物理中断，
  没有廉价又确定的办法让场景里的 vCPU 暂时收不到 kick。
- **D1 的四个调用点只有评审看过**；`vgicd_spi_hw` 本身有 host 测试。**settle 跳过已确认 vCPU 的那一步没有测试。**
- **SYSTEM_OFF 的窗口**：被 SYSTEM_OFF 扫为 OFF 的 vCPU，从 OFF 发布到 kick 落地之间（大约一次 IPI）guest 可能还在运行，
  `drained` 已把它当作确认过。最坏是新主人一次中断被提前停用，旧 guest 掌握不了这个时机。2026-12-26 补：核实后不修，`drained()` 里有 `shortcut:` 注释，见[中断状态缺口](../superpowers/specs/2026-12-26-irq-state-gaps.md)第 5 项。
  2026-12-28 补：已修，见[SPI 转交的缺口](../superpowers/specs/2026-12-28-spi-handover-gaps.md) R2。
- **每次陷入的 DIR，只要是直通 SPI 的，就取一次全局 `pt_lock`**（见上面的代价）。
- **PCI 形式的 assign** 在同样情况下回 EINVAL，DM 当作 "MSI only" 放弃 INTx，安全失败；只在运行中的 VM 被 hc release
  之后立刻经 PCI assign 时会遇到，DM 自己不这样做。
- **`vgic.c` 的 `vgic_spi_state` 无锁读绑定**（上一片记下的）：~~最坏让 guest 读到新主人那条线的 1 位 pending 状态，不产生动作。~~ 2026-12-26 补：跨 VM 的读法已由本片的 `drained` 关闭；剩下的漏读只改注释，见[中断状态缺口](../superpowers/specs/2026-12-26-irq-state-gaps.md)第 2 项。
