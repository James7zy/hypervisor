# ARM：直通 SPI 在 vCPU 之间迁移时的正确性（QEMU 门禁加 GIC-600 证据）

状态：完成（2026-12-24，fix `7ef47c6a`、test `e5f044c3`）。Jira：HV-292。结果见[报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)。

## 问题（读代码所得，待证实）

- `irq_handler.c:232` 的 ponytail 注释：直通 SPI 改路由后，guest 可能在另一个 PE 上 deactivate；QEMU 允许，GIC-600 未确认。
- 2026-12-24-arm-vgic-hw-lr-state.md 的已知缺口：直通 SPI 与 PMU 的两种交接只有 QEMU 临时探针的证据，没有硬件证据，也没有固定的门禁步骤。
- 现有覆盖：irqinj 场景改一次路由；Linux 门禁在 CPU 热插拔时迁移一次 INTx。没有「持续来中断的同时反复改路由」。

## 要回答

1. 硬件关联（HW=1）的列表寄存器在 PE A 上装入，vCPU 换到 PE B 或 SPI 改路由之后，deactivate 发生在哪个 PE？GICv3 规范（IHI 0069）对 SPI 是否允许？引用条款，不凭记忆。
2. 改路由时该 SPI 处于 Pending / Active / Pending+Active 三种状态，各自在代码里怎么走；会不会丢、多出一次、或一直 Active（设备从此没有中断）。
3. 中断持续到来时反复写 smp_affinity：QEMU 上能否复现丢失或卡死。
4. RK3588 上哪个直通设备能用 SPI：VM1 的 RTL8125 用 pci=nomsi 走 INTx 是否可行；只允许 link-local ping。
5. 如果代码已经正确，产出是固定门禁步骤加真机证据，并删掉那条 ponytail 注释；不为改而改。

## 验证

QEMU 门禁加 RK3588（最多上电 2 次）。时间盒 1 天。

## 决定（2026-12-24，依据 rk3588-gates/ptspi/red/scope.md 与上板读数）

- **D1**：跨 PE 失活是规范允许的（IHI 0069G §4.1.1），代码不改，只把 irq_handler.c 的 ponytail 注释换成依据。
- **D2**：运行期改物理路由（`gic_spi_route` 由 guest 写 GICD_IROUTER 触发）改为：先 disable 该 SPI 并等 RWP，再写 IROUTER，再恢复使能。理由：GIC-600 勘误 1494863，写已使能 SPI 的 IROUTER 时总线可能不响应，直到下一次触发；guest 能自己反复触发，停住的是 EL2。Linux 同样 mask 后再写。
  - 依据的强度：勘误原文没拿到（Arm 与 Intel 的链接都是 404），只有搜索摘要，写明影响 r0p2–r1p6，规避办法是先写 ICENABLER。板上 IIDR = 0x0201743B（variant 1，revision 7）；对应 r1p6 未经手册核实。
- **D3**：不能让已释放的线重新使能：disable / 写 / enable 与 bind、unbind、reset 必须互斥，或者只在绑定仍有效时才恢复使能。
- **D4**：路由没有变化时不碰硬件。
- **D5**：disable 期间到来的中断必须保留（pending 由 Distributor 保存），storm 场景仍要求一次不丢。
- **不做**：在真机上复现勘误本身。
- **已知缺口（下一片）**：run_linux_xvm_test.py 的外部 abort 步骤在内核还在打印 oops 时就发下一条命令，回显混进来会误报，加压时出现过一次。
  2026-12-24 补：GREEN 的临时 runner 加压跑了两次，两次都在这一步失败（storm 本身都是 6000/6000）；验收的 3 次 `make test-linux` 里撞上 1 次。
  2026-12-25 补：已修（`05229f25`），见[spec](2026-12-25-linux-gate-abort-race.md)。

## 最终做法

- **要回答的 5 个问题**：
  1. 失活发生在 guest 执行 EOI / DIR 的那个 PE，HW=1 的 LR 把失活请求送到 Distributor；IHI 0069G §4.1.1 明确允许 SPI 由另一个 PE 失活（另见 §12.4.6、§6.2）。
  2. 三种状态都不丢、不重复、不卡住，逐项走向见 scope.md 的 Q2 和报告的表。
  3. QEMU 上复现不了：裸机 storm 和 Linux edu INTx 加压的计数都对得上。
  4. 不可行：RK3588 的 PCIe INTx 汇总成控制器的 legacy SPI，要经 `PCIE_CLIENT_INTR_STATUS_LEGACY` 解复用；rk3588 的 `BOARD_PCIE_INTX` 是 0。板上改用裸机 storm，软件 pend 一个空闲 SPI。
  5. 跨 PE 失活这一项代码确实不用改：storm 进了 `test-qemu-irqinj`，ponytail 注释换成依据。D2 是另外改的。
- **D2、D5**：`vgic_post_run` 对直通 SPI 依次 `gic_spi_disable`（含 RWP）→ `gic_spi_route` → 新的 `gic_spi_enable`。pending 留在 Distributor，Active 保持。
- **D3**：互斥。新加一把叶子锁（`vgic_v3_mmio.c` 的 static `pt_lock`）。物理一侧的 bind、unbind 搬进 `vgic_v3_mmio.c`，成为 `vgicd_spi_bind`（按此刻的 IROUTER 算目标、`gic_spi_config`、记 `pt_phys`）和 `vgicd_spi_unbind`（清 `pt_phys`、`gic_spi_disable`），整段在锁下；改路由在同一把锁下读绑定和目标并完成关、写、开。改路由落不到两步之间，锁内的先后不再要紧（变异 unb-rev 因此通过）。ICACTIVER 和清 pending 集合留在锁外。`vgicd_spi_set_phys` 删掉了。没有直接用 `ptdev_lock`：它属于通用层，而改路由跑在 arch 里、`vgic_mmio_lock` 放掉之后。锁序是生命周期锁 → `ptdev_lock` → `pt_lock`。
  - 2026-12-25 补：guest 的 GICD_ISPENDR / ICPENDR 当时还在 `pt_lock` 外读绑定，线换主时可能动到新主人的线；已修（`622bb873`）：对绑定了直通线的位，两条写路径在 `pt_lock` 下再读一次绑定并操作物理线（软件 SPI 和 word 0 不取锁），多了锁序 `vgic_lock` → `pt_lock`，见[spec](2026-12-25-arm-pt-spi-owner.md)。
- **D4**：`irouter_write` 只在 `vgicd_spi_target` 算出的目标 vCPU 变了时置 `post.reroute`；写同一个值不碰硬件，也不再搬软件 pending 集合。
- **设计模式**：没有引入新结构。沿用 `vgic_post` 的「锁内记、锁外做」，再加一把叶子锁。
- **板上**：GICD_IIDR `0x0201743B`、GICD_TYPER `0x007b040f`（INTID 0–511，480 个 SPI；scope.md 写的「988 个 SPI」不对）。两次上电都**没有跑到 storm**，都是我们板上脚本的问题（第一次是临时场景补丁漏改控制台 SPI 号，第二次是驱动脚本等标记的顺序）；Linux 回归通过。板上的 storm 留给下一片的上电。
  - 2026-12-25 补：板上的 storm 在 develop `6895ff20`（hypervisor 代码同 `7ef47c6a`）上补跑，1 次上电：4000 / 4000，1,468,992 次改路由写，每次写最小 / 平均 / 最大 0.58 / 0.89 / 7.9 µs；之后经测试专用钩子发 PSCI SYSTEM_RESET 回到 U-Boot，Linux 回归通过。限度：3998 次落在 vCPU0、2 次落在 vCPU1，第二个核上的投递在硬件上几乎没有覆盖到，原因只是推测；没有丢失也说明不了板上有没有这条勘误。见[报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)的「2026-12-25 补：板上的 storm」。
- **验收**：见[报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)的「门禁」与「已知缺口」。
