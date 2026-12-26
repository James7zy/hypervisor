# ARM：Guest 的 pending/active 写不得碰到已换主的直通 SPI

日期：2026-12-25　状态：完成（fix `622bb873`、test `f46e4e8a`）　Jira：HV-292

## 问题

`vgic_v3_mmio.c` 在 Guest 写 GICD_ISPENDR / GICD_ICPENDR 时，先无锁读出绑定的物理 SPI（`vgicd_spi_phys`），
再操作物理 Distributor（置 pending、清 pending、清 active）。两步之间该 SPI 可能已被解绑并绑给另一个 VM，
操作便落到新主人的中断线上：多出一次中断、丢掉一次中断，或把正在处理的中断提前解除 active。
`pt_lock` 已保护绑定、解绑与改路由，这两条路径还没有用它。

## 范围

1. 核实两条路径的窗口，以及读绑定的其它位置（`vgic.c` 建 LR 与 pending 移交处）是否有同类问题。
2. 读绑定与随后的物理操作放进同一临界区；锁序保持 `pt_lock` 为叶子。
3. host test 用真实函数覆盖该竞态，去掉锁后测试必须失败。

不做：其它已知缺口（irouter 的普通写、UART SPI 路由假设、host test 忙等），新发现的缺口只记录。

## 验证

D：make test、test-linux、irqinj、soak、dm_tee；RK3588：改路由压力场景与 Linux 回归（同一次上电，至多 2 次）。

## 决定

2026-12-25，采用 RED 范围分析（`rk3588-gates/ptbind/red/scope.md`）推荐的最小修复：

- **ISPENDR**（`vgic_post_run`）与 **ICPENDR**（`vgicd_write`）逐位先无锁读一次绑定（`vgicd_spi_phys`）：
  - 为 0（软件 SPI）或 word 0（SGI/PPI）：不取锁，走软件路径（inject / resample）。这样一个 VM 自己的 SPI
    不会排在别的 VM 的 reroute 或 bind 后面；之后才完成的 bind 相当于排在这次写之后。
  - 非 0：取 `pt_lock`，在锁内**再读一次**，按第二次读的结果操作物理线（set_pending / clear_pending /
    clear_active），第二次读为 0（期间已释放）则走软件路径。每一位只走两条路径之一。
  - 2026-12-25 评审（m3）后改为此形态；最初版本对每个置位都取全局 `pt_lock`，软件 SPI 也不例外。
- 锁序 `vgic_lock → pt_lock`，`pt_lock` 仍是叶子锁（持有时只访问 GIC 寄存器，不取其它锁）；
  `pt_lock` 与 `vgicd_spi_bind` 上方描述该锁的注释同步更新。
- `was`（Guest 丢弃的 pending 副本）仍在锁外由 `vgic_spi_clear` 求得（它取 spi_lock，放进锁内 `pt_lock` 就不再是叶子）。
  锁内读到的绑定保证操作的总是本 VM 当时拥有的线；但若该线在两步之间被释放又绑回**同一个** VM，`was` 属于旧绑定，
  可能提前 deactivate 新绑定 pend 的副本，只影响本 VM 自己的线（level 线会再收到一次）。
  代码里以 `shortcut:` 注释记下，升级条件是 `pt_lock` 允许不再是叶子。
  2026-12-26 补：重新核实过，限度准确：没有换绑时 `was` 对清除与同时到达的中断都给出 GIC 允许的结果；不改，见[中断状态缺口](2026-12-26-irq-state-gaps.md)第 3 项。
- 设计模式：沿用已有的“单锁保护绑定与其使用”（与 reroute 同一 `pt_lock` 临界区），不引入新结构。

已知缺口见下面「最终做法」的最后一节。

## 最终做法

fix `622bb873`，test `f46e4e8a`，基于 develop `425511db`。依据 `rk3588-gates/ptbind/red/scope.md`、`green-rv/`、`gate/sum`、`board/sum`。
上一轮（fix `aff4088d` / test `9a38fab0`，每个置位都取 `pt_lock`）的门禁和上板记录在 `gate/history-9a38fab0/`、`board/history-9a38fab0/`。

### 两处竞态

换主的路径是 Service VM 的 `hc_ptdev_release` → `ptdev_release` → `vgicd_spi_unbind`，再 `hc_ptdev_assign` → `vgicd_spi_bind`。
它们取生命周期锁、`ptdev_lock` 和 `pt_lock`，既不暂停原来的 VM A，也不等 A 的 vCPU 退出陷入；A 的陷入路径只持 A 自己的
`vgic_lock`。所以 A 在一个 pCPU 上处理一次写时，另一个 pCPU 可以把线 P 完整地解绑、再绑给 VM B。

- **ISPENDR**（`vgic_post_run`，修改前不持锁）：A 读到 `phys = P` 之后，P 被解绑并绑给 B，A 再 `gic_spi_set_pending(P)`：
  B 多收一次中断。落在解绑和绑定之间时，pending 留在 Distributor 里，下一次绑定立刻投出去，结果一样。
- **ICPENDR**（`vgicd_write`，持 A 的 `vgic_lock`）：A 清自己的 pending 集合得到 `was`，读到 `phys = P`，之后 P 换给 B，A 再
  `gic_spi_clear_pending(P)`，`was` 为真时还 `gic_spi_clear_active(P)`：丢掉 B 一次还没确认的 pending（边沿就丢了），
  或者把 B 正在处理的中断提前解除 active。

```mermaid
sequenceDiagram
    participant A as VM A 的 vCPU<br/>（陷入，持 A 的 vgic_lock）
    participant S as Service VM<br/>（另一个 pCPU）
    participant D as 物理 GICD
    A->>A: 写 ICPENDR：清 pending 集合，was = 真
    A->>A: 无锁读 pt_phys = P
    S->>D: release：vgicd_spi_unbind(A, P)
    S->>D: assign：vgicd_spi_bind(B, P)，P 使能并路由到 B
    Note over D: B 的一次中断被确认，在 B 的 HW=1 LR 里 Active
    A->>D: 修改前：ICPENDR(P)，ICACTIVER(P)：B 的中断被提前解除 active
    Note over A,D: 修改后：第一次读非 0 时取 pt_lock 再读一次，按第二次读的结果动作；<br/>读到 0 走软件路径，P 不会被碰到
```

### 锁序与代价

- 锁序见「决定」；另有原来的生命周期锁 → `ptdev_lock` → `pt_lock`。没有人持着 `pt_lock` 去取 `vgic_lock`，没有 ABBA。
- 只有绑定了直通线的位才取锁，按位取放，每次 1 次读加至多 2 次 GICD 写（ICPENDR、ICACTIVER 都不等 RWP）。软件 SPI 和 word 0
  不取锁，所以一个 VM 自己的软件 SPI 不会排在别的 VM 的改路由或绑定后面。`pt_lock` 是全局 ticket lock，FIFO，不会饿死。

### 测试（`f46e4e8a`）

`tests/host/vgic_mmio_test.c` 新增两线程的用例，直接调用真实的 `vgicd_write`、`vgic_post_run`、`vgicd_spi_bind`、`vgicd_spi_unbind`。
guest 线程对 VM1 的 SPI 40（绑定物理 72）写 ICPENDR，再写 ISPENDR。

- **第 1 轮**：写对 72 的第一次物理动作停住，另一个线程把 72 从 VM1 解绑、绑给 VM0 的 SPI 42，最多等 50 ms。ICPENDR 有一份要丢的
  pending 副本，所以还会 deactivate，这一步也停住。此后对 72 的任何物理 pending / active 动作都记为 stray，断言为 0。
- **第 2 轮**：检查绑定是在锁内再读的。写开始时，另一条线的 bind 持着 `pt_lock` 50 ms，并在锁内把 72 换给 VM0，相当于在写的
  「读绑定」和「取锁」之间完成了一次释放加绑定。只读一次、读在锁外的写仍会动 72，记为 stray。
- **第 3 轮**：写一个没绑定的 SPI 或 word 0 不取锁：bind 持着锁时，这次写必须照样完成。

结果（`gate/local.txt`、`gate/red-develop*.txt`）：

| 代码 | 16 CPU | 2 CPU | 1 CPU |
|---|---|---|---|
| develop 的 `vgic_v3_mmio.c` | FAIL：ICPENDR 动了 72 两次，ISPENDR 一次 | 同左 | 同左 |
| fix `622bb873` | 3/3 PASS | 3/3 PASS | 3/3 PASS |

变异，每个在 16 / 2 / 1 CPU 上各跑 5 次，都是 5/5 FAIL：

| 变异 | 改了什么 | 测试报的 |
|---|---|---|
| is-nolock / ic-nolock | ISPENDR / ICPENDR 不取 `pt_lock` | 动了已给 VM0 的 72 |
| is-readout / ic-readout | 只在锁外读一次绑定 | 同上，`read before` |
| ic-actout | `gic_spi_clear_active` 挪到锁外 | 同上（1 次） |
| is-softlock / ic-softlock | 每个置位都取锁（上一轮的形态） | 没绑定的 SPI（ICPENDR 还有 word 0）等了 `pt_lock` |

### 门禁

最终版本 fix `622bb873`、test `f46e4e8a`（`gate/sum`）：

| 项目 | 平台 | 结果 |
|---|---|---|
| `make host-test` | 本机，16 CPU | rc=0，98 行 PASS，失败行与上一轮同形；`vcpu_state_race_test` 不在 2 CPU 上跑（已知挂起） |
| `vgic_mmio_test` | 本机，16 / 2 / 1 CPU 各 3 次 | 全部 PASS；同一测试换成 develop 的 `vgic_v3_mmio.c` 在三种 CPU 数上都 FAIL |
| `--self-test` ×5、4 个 check 测试、vmx_controller、check-arch-boundary、check-offsets | 本机 | rc=0 |
| `make test` ×2 | QEMU（D） | rc=0，每次 58 行 `^ALL PASS`，4 行 FAILED（「forbidden … absent」）和 1 行 quiescence FAIL 与基线相同；storm `got=4000`，cpu0 / cpu1 = 2603 / 1397、2580 / 1420 |
| `test-qemu-irqinj` ×5 | QEMU（D），另一个 slot 同时跑 soak | 都 `ALL PASS`，`got=4000`；cpu1 997 / 1155 / 1252 / 1437 / 1033 |
| `make test-linux` ×2 | QEMU（D） | rc=0（344 s、371 s）；没有内核行落进命令回复，不用重跑；三处中止步骤（VM2 / VM1 / VM0）都干净 |
| `make test-soak` | QEMU（D） | `SOAK PASS seconds=1801 samples=30` |
| `optee-check dm_tee` | QEMU（D） | PASS |
| x86 产物 | 本机，`425511db` 对 `f46e4e8a` | 30 个 .bin、4 个 hypervisor ELF、30 个去调试信息的 ELF 都相同 |

### RK3588

第 2 次上电（第 1 次是 `9a38fab0` 那一轮），`board/sum`、`board-storm2-20261225-013701-*.log`：

- **改路由 storm**：`got=4000`，一次不丢、一次不多，没有卡住；vCPU0 3999 / vCPU1 1；1,449,152 次改路由写，每次写最小 / 平均 / 最大
  0.58 / 0.90 / 8.2 µs，超过 10 µs 的 0 次（与 `6895ff20` 的 0.58 / 0.89 / 7.9 µs 相当）。之后固件复位回到 U-Boot，Linux 回归通过
  （`both VMs answered`）。
- **它覆盖了什么**：本片改的 guest 写路径在板上只走了 storm 之前的两步，都是线的主人 VM1 自己的写：第 3 次投递时的 ISPENDR 重发，
  以及第 4 次投递之后丢弃那一步里的 ISPENDR / ICPENDR / ISPENDR；第 4、5 次投递都到了（`pt cpu0 n=4`、`n=5`），说明主人自己的写
  照常动到自己的线。storm 的 4000 次 pend 走的是 EL2 测试钩子（EL2 直接写物理 GICD_ISPENDR），不经过改过的路径。
- **竞态本身只在 host 测试里出现过**，板上没有换主的场景。

### 已知缺口

1. ~~**unbind 后留在原 VM 里的 HW=1 LR**~~（`rk3588-gates/ptlr/red/analysis.md`）：只有线绑给另一个 VM 之后才有害，在那之前这些动作
   都落在一条已关、已清 active 的线上。之后原 VM 能通过旧 LR 的 pINTID 动到新主人的线：
   - guest 以 EOImode=0 EOI（Linux guest 就这么用）：硬件直接 deactivate 物理线，不陷入；
   - EL2 代做的：DIR（EOImode=1，`gic_deactivate`）、ICPENDR / ICACTIVER（`vgic_lr_clear_vcpu` → `gic_spi_clear_active`）、
     CPU_OFF（`vgic_cpu_off`）：都会提前结束新主人正在处理的中断；
   - 旧副本 Active 时 guest 再写 ISPENDR（`vgic_flush` → `gic_spi_set_pending`）：给新主人送去多余的中断；
   - `take()`（`vgic.c:236`）建 LR 时也无锁读绑定，unbind 刚完成后仍可能建出这样一条 LR。
   这是读代码得出的，没有观察到。本片只修了 Distributor 路径；`vm.c` 里 unbind 注释原来的「harmless」已改正，`vgicd_spi_bind`
   上方的注释也限定为「through the distributor」。留给下一片。
   2026-12-25 补：已修（`9487bbe0`）。在 QEMU 和 RK3588 上复现了六种情形（eoir、dir、icactiver、ispendr、icpendr、cpu_off），修复前新主人的中断被提前停用或多收一次；现在 EL2 代做的物理动作先在 `pt_lock` 下核对绑定，`vgic_flush` 在释放之后把旧的 HW=1 项改成软件副本，把线给另一个 VM 之前等旧主人正在运行的 vCPU 确认（否则回可重试的 `HC_EBUSY`），见[spec](2026-12-25-arm-pt-lr-withdraw.md)。
2. **`vgic.c:677`（`vgic_spi_state`，guest 读 pending 状态的路径）无锁读绑定**：~~最坏让 guest 读到新主人那条线的 1 位 pending 状态~~，
   不产生任何动作。2026-12-26 补：读到新主人的位已由 9487bbe0 关闭（换主要等读者的 vCPU 确认）；剩下的是一个正在投递的直通 SPI 可能被一次读漏掉，与已接受的“一次读可能滞后”同类，只改注释，见[中断状态缺口](2026-12-26-irq-state-gaps.md)第 2 项。
3. **`was` 的限度**（见「决定」）：线在两步之间被释放又绑回同一个 VM 时，只影响本 VM 自己的线，代码里有 `shortcut:` 注释。2026-12-26 补：核实后保留，不修（[中断状态缺口](2026-12-26-irq-state-gaps.md)第 3 项）。
4. **ISACTIVER 写**用 `phys == 0` 判断是否是软件 SPI，只动本 VM 自己的软件 LR，不碰物理 Distributor；最坏是本 VM 一条刚绑定的
   直通线多一个软件 Active 副本，没有跨 VM 的危害，不处理。
