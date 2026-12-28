# ARM：直通 SPI 改路由——跨 PE 失活有了规范依据，改物理路由前先关掉这条线

> 日期：2026-12-24。设计与决定见 [spec](../superpowers/specs/2026-12-24-arm-pt-spi-reroute.md)（Jira HV-292）；
> 调查与 RED 见 `hv-artifacts/rk3588-gates/ptspi/red/scope.md`。fix `7ef47c6a`，test `e5f044c3`，基于 develop `8a2dfc12`。
> 改动只在 hypervisor 的 arm64 vGIC 与物理 GIC 驱动（`vgic_v3_mmio.c`、`guest/vm.c`、`irq/gic_v3.c`、`irq_handler.c` 的注释），
> DM、hsm.ko 和镜像都不变。

## 问题

- `irq_handler.c` 有一条 `ponytail:` 注释：guest 改了直通 SPI 的路由之后，可能在另一个 PE 上 deactivate 它；
  QEMU 允许，GIC-600 上没有确认过，要在 RK3588 上确认，不行就改用 GICD_ICACTIVER。
- [HW LR 状态报告](2026-12-24-arm-vgic-hw-lr-state.md)的已知缺口：没有取到 GIC 规范原文；直通 SPI 的交接只有 QEMU 临时探针的证据，
  没有固定的门禁步骤。
- 门禁里没有「中断不停到来时反复改路由」：`test-qemu-irqinj` 只改一次路由，Linux 门禁只在 CPU 热插拔时迁移一次 INTx。

## 结论

### 跨 PE 失活：规范允许，代码不用改

依据是 GIC 规范原文（Arm IHI 0069G，ID011821，RED 调查从 Arm 官方 PDF 取得）：

- §4.1.1「Deactivation」："SGIs and PPIs must be deactivated by the PE that activated the interrupt. SPIs can be deactivated by a different PE."
- §12.4.6 ICH_LR<n>_EL2，HW 位 [61]："A deactivate interrupt request is sent to the Distributor when the virtual interrupt is
  deactivated, using the pINTID field from this register to indicate the physical interrupt ID."
- §6.2："If the virtual interrupt is associated with a physical interrupt, then the associated physical interrupt is deactivated."

HW=1 的 LR 把失活请求送到 Distributor，不要求是确认它的那个 PE。我们的 vCPU 和 pCPU 静态绑定，「换 PE」只会以两种形式出现：
改路由把还在软件 pending 集合里的副本搬到新目标；物理路由还没跟上时，EL2 在旧 pCPU 确认，再按新路由注入另一个 pCPU 上的 vCPU。
RED 调查里一次带计数的 4000 次 storm（develop，临时探针）中，619 个副本在一个 pCPU 上确认、在另一个 pCPU 上经 HW LR 失活，
其中 201 个是改路由搬过去的；计数全对。所以那条注释换成了依据，代码不改。

改路由时副本在各处的走向（详见 scope.md 的 Q2、Q3）：

| 改路由时副本在哪 | 走向 |
|---|---|
| 物理 pending，还没确认 | 新路由的 pCPU 确认，或 GIC 已交给旧 pCPU、由那里的 EL2 确认；注入都按当时的 vGIC 路由选目标 |
| 旧 vCPU 的软件 pending 集合 | `vgic_spi_clear` 与 flush 在 `spi_lock` 下只有一个赢；改路由赢了就投给新目标，只搬一次 |
| 旧 vCPU 的 LR 里，pending 或 Active | 留在原 vCPU 完成；它先 CPU_OFF 时由 `vgic_cpu_off` 转交 |
| Active 期间又来一次 pend | 变成物理 pending（guest 的 ISPENDR，或 flush 被 Active 的 HW 槽挡回），失活后按当时的路由再触发 |

### 另一发现：GIC-600 勘误 1494863，写已使能 SPI 的 IROUTER

- 搜索摘要给出的内容：GIC-600（PL690）勘误 1494863，GIC-600AE（PL692）的同类勘误 1568841（"SPI recall failure without subsequent
  trigger"）：软件改 GICD_IROUTER 时，ACE-Lite slave 接口可能一直不响应，直到下一次触发或 CPU 处理这个中断。规避办法是
  改路由前先写 GICD_ICENABLER 关掉这个 SPI，摘要说这也是 Linux 驱动的标准做法。spec 记下的摘要说 GIC-600 受影响的版本是 r0p2–r1p6。
- **证据的强度**：Arm 的勘误原文没有拿到（Arm 与 Intel 的链接都返回 404），上面只是搜索摘要。板上读到 GICD_IIDR = `0x0201743B`
  （ProductID 0x02 = GIC-600，Variant 1，Revision 7，Implementer 0x43B = Arm）。我们把它当作 r1p6，但**没有对照 TRM 核实**；
  所以这块板是否受影响并没有确认。**在我们的板上也没有人见过这个勘误发生。**
- 为什么还是要改：运行期改物理路由由 guest 写 GICD_IROUTER 触发，guest 想写多少次就写多少次。撞上的话，卡住的是 EL2 那条
  store，这个 pCPU 此时关着中断；在一块安静的板子上，下一次触发可能要很久。Linux 的 `gic_set_affinity` 也是先 mask、写 IROUTER、
  再 unmask。bind 时的 `gic_spi_config` 本来就是 disable → 改路由 → enable，只有运行期那一处直接写。
- 不适用的另一条：Linux 里唯一相关的 GIC 勘误是 GIC-700 的 2941627（按 IIDR `0x0400043b` / `0x0402043b` 匹配，目标 redistributor
  睡眠时丢失唤醒）。RK3588 是 GIC-600，我们启动后也不会让 redistributor 睡眠。

## 现在的做法（`7ef47c6a`）

- **改路由时先关掉这条线**：`vgic_post_run` 处理 `post.reroute` 时，对直通 SPI 依次 `gic_spi_disable`（ICENABLER，等 RWP）、
  `gic_spi_route`（IROUTER）、新的 `gic_spi_enable`（ISENABLER）。关着的这段时间里，pending 状态（电平或边沿）留在 Distributor，
  Active 的保持 Active；storm 场景照样要求一次不丢。
- **重新使能不能打开已经释放的线**：新加一把叶子锁（`vgic_v3_mmio.c` 的 static `pt_lock`；和 `guest/pt_mmio.c` 里同名的 static 锁
  不是一把）。物理一侧的 bind 和 unbind 搬到改路由旁边，整段在这把锁下：
  - `vgicd_spi_bind`：按影子里**此刻**的 IROUTER 算目标 pCPU，`gic_spi_config`（配置、改路由、清旧 pending、使能），再记 `pt_phys[virt]`。
  - `vgicd_spi_unbind`：清掉 `pt_phys[virt]`，再 `gic_spi_disable`。
  - 改路由在同一把锁下读绑定和目标，再关、写、开。三段互斥，改路由落不到 bind 或 unbind 的两步之间，所以锁内的先后不再要紧；
    bind 也不会用一个中途被改掉的路由。两个 vCPU 同时改同一条线的路由，后拿到锁的那个读到影子里最新的 IROUTER，物理路由以它为准。
  - `vm_arch_ptdev_bind` / `unbind` 只调这两个函数；unbind 之后的 ICACTIVER 和清 pending 集合留在锁外（改路由不碰这两样，pending 集合
    要取 `spi_lock`）。`vgicd_spi_set_phys` 删掉了。
- **锁序**：生命周期锁 → `ptdev_lock` → `pt_lock`（ADR-0037 的「`ptdev_lock` → arch」；2026-12-25 补：还有 `vgic_lock` → `pt_lock`，guest 的 ICPENDR，见[spec](../superpowers/specs/2026-12-25-arm-pt-spi-owner.md)）。`vgic_post_run` 在 `vgic_mmio_lock` 放掉之后
  单独取它。锁内只有 GICD 的 MMIO 和 RWP 轮询，不取别的锁。`ptdev_lock` 属于通用层，arch 的改路由路径拿不到，所以没有直接用它。
- **路由没变就不算改路由**：新的 `irouter_write` 在 `vgic_mmio_lock` 下写影子，只有 `vgicd_spi_target` 算出的目标 vCPU 变了才置
  `post.reroute`。写同一个值、只改高 32 位里 Aff3、或 IRM=1 仍落到 vCPU0，都不碰硬件，也不再搬软件 pending 集合
  （以前每次写都搬一遍）。还留在旧 vCPU 集合里的副本照常由那个 vCPU 的 flush 列出，是合法的投递。
- **代价**：guest 每改一次路由，多一次 RWP 等待，上限由 GIC 决定（2026-12-28 补：EL2 最多等 10 s，见 [spec](../superpowers/specs/2026-12-28-bounded-hw-waits.md)）；路由没变的写没有代价。~~板上的耗时**没有测到**（见「门禁」）。~~ 2026-12-25 补：板上测到了，每次 IROUTER 写平均 0.89 µs、最长 7.9 µs（见下面「2026-12-25 补：板上的 storm」）。
- `irq_handler.c` 的 `ponytail:` 注释换成依据：SPI 可以由另一个 PE 失活（IHI 0069G 4.1.1），HW=1 的 LR 把失活送到 Distributor。

```mermaid
sequenceDiagram
    participant G as guest vCPU（VM1）
    participant M as vgicd_mmio_handler<br/>（持 vgic_mmio_lock）
    participant P as vgic_post_run<br/>（同一 pCPU，放锁之后）
    participant D as 物理 GICD
    participant U as vm_arch_ptdev_unbind<br/>（另一 pCPU，持 ptdev_lock）
    G->>M: 写 GICD_IROUTER[n]
    M->>M: irouter_write：目标 vCPU 变了才置 post.reroute = n
    M-->>P: 放 vgic_mmio_lock
    alt 改路由先拿到 pt_lock
        P->>P: 取 pt_lock，读 pt_phys[n] 与目标 vCPU
        P->>D: ICENABLER，等 RWP
        P->>D: IROUTER = 目标 vCPU 的 pCPU
        P->>D: ISENABLER
        P->>P: 放 pt_lock
        U->>U: vgicd_spi_unbind：等到 pt_lock
        U->>D: 锁内：pt_phys[n] = 0，ICENABLER + RWP
    else unbind 先拿到 pt_lock
        U->>D: vgicd_spi_unbind，锁内：pt_phys[n] = 0，ICENABLER + RWP
        P->>P: 取 pt_lock，读到 pt_phys[n] == 0：不碰硬件
    end
    U->>D: 锁外：ICACTIVER，清各 vCPU 的 pending 集合
    P->>P: 其它 vCPU 集合里的 n 搬到新目标
```

## 测试（`e5f044c3`）

- **storm**（`tests/arm64/irqinj/irqinj_main.c`、`run_irqinj_test.sh`，进 `test-qemu-irqinj`，也就进了 `make test`）：
  VM1 的 vCPU0 在紧循环里把 line 45 的 IROUTER 在 vCPU1、vCPU0 之间来回写（每 64 次看一眼控制台）。同时 VM0 经测试钩子
  对物理 SPI 写 GICD_ISPENDR，先按电平绑定 2000 次，再按边沿绑定 2000 次，每次都等上一次既不 pending 也不 Active 再写；每种模式
  开始时绑定、结束时释放，所以释放也发生在改路由的同时。runner 发 `x` 让 VM1 停下，要求 `got=4000`，两个 vCPU 都不为 0。
  丢一次表现为少，多一次表现为多，物理 SPI 一直 Active 表现为一次 pend 一秒内没完成，VM0 报 `FAIL storm stuck`。
- **测试钩子的读序**（`tests/svm/ptdev_hook.h` op 3）：状态读多了 pending 位，并且先读 pending、再读 active。反过来读时，
  pend 恰好在两次读之间从 pending 变成 Active，会读成「两者都不是」，RED 调查里因此误报过卡住。
- **host 测试**（`tests/host/vgic_mmio_test.c`，Makefile 给它加 `-pthread` 和 `gic_v3.h` 依赖）：用桩模拟物理 SPI 的使能和路由。
  - 改了路由必须按 D（disable）、R（route）、E（enable）的顺序，且不许写已使能 SPI 的路由；路由没变、或线已释放，什么都不碰；
    bind 按寄存器此刻的值改路由。
  - 竞争用的是真的 `vgicd_spi_bind` / `vgicd_spi_unbind`：每轮一次改路由对一次 bind 或 unbind，释放的线必须关着，绑定的线必须开着、
    路由与影子一致；再让两个 vCPU 同时改路由，结果相同。第二个 vCPU 就是测试主线程，所以最多两个线程；交接时让出 CPU，每段竞争
    到固定轮数或时间上限就停。16 CPU 和空闲的 2 CPU 上跑满 1000000 轮 bind / unbind、200000 轮双 vCPU；2 个忙 CPU 上只跑到
    几百轮（`green-rv2/clean-2cpu-busy.txt`：499 / 167、347 / 110），照样结束，但抓到的竞争少得多。

变异（host 测试的在 `rk3588-gates/ptspi/green-rv2/`，每个跑 5 次；QEMU 的三个在 `green/`，跑在 fix 的前一版上，那一版改路由的代码与
`7ef47c6a` 只差注释；RED 的三种在 `red/logs/`）：

| 变异 | 改了什么 | 16 CPU | 2 CPU | QEMU storm |
|---|---|---|---|---|
| always | 目标没变也改路由 | 5/5 FAIL | 5/5 FAIL | |
| noenable | 去掉 `gic_spi_enable` | 5/5 FAIL | 5/5 FAIL | FAIL `pt physical reroute` |
| noisable | 去掉改路由前的 `gic_spi_disable` | 5/5 FAIL | 5/5 FAIL | **通过**，got=4000 |
| nolock | 改路由不取 `pt_lock` | 5/5 FAIL | 5/5 FAIL | |
| physout | 改路由在锁外读绑定和目标 | 5/5 FAIL | 5/5 FAIL | **通过**，got=4000 |
| targetout | 改路由只在锁外读目标 | 4/5 FAIL | 1/5 FAIL | |
| bind-pubout | bind 在锁外记 `pt_phys` | 5/5 FAIL | 4/5 FAIL | |
| bind-stale | bind 在锁外读目标 | 5/5 FAIL | 5/5 FAIL | |
| unb-nolock | unbind 不取 `pt_lock` | 5/5 FAIL | 5/5 FAIL | |
| unb-nolock-rev | unbind 不取锁，且先关再清 `pt_phys` | 5/5 FAIL | 5/5 FAIL | |
| unb-rev | unbind 仍在锁内，只是先关再清 `pt_phys` | 0/5 | 0/5 | |
| RED：lost / stuck / doubled | 搬走的直通 pend 丢掉并释放 / 丢掉但留在 Active / 复制一份 | | | `got=3906` / `level sent=1` 卡住 / `got=4290` |

- unb-rev 本来就该通过：两步都在锁内，先后不影响改路由。它说明锁内的顺序确实不再要紧。
- targetout 和 2 CPU 上的 bind-pubout 不是每次都抓到：它们靠竞争窗口，CPU 少时撞上的次数少。
- QEMU 不模拟这条勘误，storm 里的释放也很少恰好撞上改路由，所以「关」和「锁」只有 host 测试抓得住；QEMU 的 storm 抓的是丢、多、卡住。

## 门禁

最终版本：fix `7ef47c6a`、test `e5f044c3`。D 上的门禁跑在 test `64c882c1` 上（`rk3588-gates/ptspi/gate/sum`）；`e5f044c3` 与它只差
`tests/host/vgic_mmio_test.c`，这个 host 测试在 `e5f044c3` 上的结果在 `green-rv2/`。

| 项目 | 平台 | 提交 | 结果 |
|---|---|---|---|
| `make host-test` | 本机 | `64c882c1` | rc=0，98 行 PASS；静态检查、各自检、check-arch-boundary、check-offsets 都 rc=0 |
| `make host-test` | 本机 | `e5f044c3` | 没有 FAIL 行，`vgic_mmio PASS (400036 assertions, 8485915 checked calls)`（`green-rv2/host-test.txt`） |
| `make host-test`，限 2 CPU | 本机 | `e5f044c3` | `vgic_mmio` PASS；整体没跑完：`vcpu_state_race_test` 在 2 CPU 上挂住（单独跑 120 s 超时，`green-rv2/host-test-2cpu-each.txt`），与本片无关，见「已知缺口」 |
| `vgic_mmio_test` 加 TSan | 本机 | `e5f044c3` | 断言 PASS；TSan 报 3 处，都是 `irouter_write`（`vgic_v3_mmio.c:350`）的普通存储对原子读，见「已知缺口」 |
| `make test` | QEMU（D） | `64c882c1` | 2 次 rc=0，每次 58 行 `ALL PASS`（与基线相同）；storm `got=4000 cpu0=3386 cpu1=614 moves=162880`、`got=4000 cpu0=3051 cpu1=949 moves=174848` |
| `test-qemu-irqinj` | QEMU（D），另一个 slot 同时跑 soak | `64c882c1` | 5 次 `ALL PASS`，每次 `got=4000`；cpu1 969 / 1237 / 1185 / 837 / 919，moves 126080–166848；没有一次只落在一个 vCPU，没有卡住 |
| `make test-linux` | QEMU（D） | `64c882c1` | 3 次：2 次 `Linux XVM PASS`，1 次（lin-1）rc=2，是 runner 外部 abort 步骤的已知竞争（2026-12-25 补：已修，见[spec](../superpowers/specs/2026-12-25-linux-gate-abort-race.md)）（`sea_only` 断言，键入的命令混进了 VM1 的 oops） |
| `make test-soak` | QEMU（D） | `64c882c1` | rc=0，`SOAK PASS seconds=1801 samples=30` |
| `optee-check dm_tee` | QEMU（D） | `64c882c1` | rc=0 |
| x86 产物对比 | 本机 | `8a2dfc12` 对 `64c882c1` | 30 个 .bin 和 4 个 hypervisor ELF 相同；26 个 x86 guest ELF 去掉调试信息后相同 |
| 裸机 storm | RK3588 | | ~~**没有跑**（见下）~~ 2026-12-25 补：在 develop `6895ff20` 上补跑，4000 / 4000，见下 |
| Linux 回归（`hv-boot-linux.py`，`HV_SEA=1`） | RK3588 | fix `7ef47c6a` 的 linux_smmu 构建 | rc=0，`both VMs answered`；VM2 reclaim、PMU 采样、SEA 步骤都通过 |

### RK3588：storm 没有在板上跑过

板上 VM1 没有能经物理 SPI 驱动的设备（见「已知缺口」），计划用裸机 storm：EL2 在一个 pCPU 上确认软件 pend 的空闲 SPI（INTID 476），
guest 从另一个 pCPU 经 HW LR 失活，只跑边沿（电平线由 ISPENDR 设的 pending 在确认时清不清除由实现定义，IHI 0069G §4.5），VM1 给每次
IROUTER 写计时。两次上电都没跑到 storm，**两次都是我们自己的板上脚本的问题**，不是 hypervisor 的问题：

- 上电 1（RED 测试 `2601f838` 的构建）：场景在 storm 之前停下，`IRQINJ VM0 FAIL console line accepted`。临时板上补丁漏改了两处 QEMU 的
  控制台 SPI 33（板上是 365）。
- 上电 2（fix `7ef47c6a` + test `64c882c1` 的构建）：驱动脚本按 QEMU 里的顺序等标记，`IRQINJ VM0 owner range rejected` 在板上比 VM1 的
  几行先打印出来，脚本没等到就停了（`board-ptspi-20261224-162157-storm.log` 第 296、303 行）。之前的步骤都正常，没有 BUG / SError /
  panic / Stage-2 fault。同一次上电的恢复启动跑了 Linux 回归，通过（见上表）。
- 所以**板上没有改路由的数字，也没有 IROUTER 写的耗时**。QEMU 上同一场景的演练（`board/rehearse-qemu-64c882c1.log`）测到每次写
  2.0 / 4.5 / 111.4 µs（最小 / 平均 / 最大），那是 QEMU 的数字，不能代替板上的。驱动脚本已改成在任意顺序里找场景行，但还没上板跑过。
- 两次上电的 U-Boot 读数相同：GICD_CTLR `0x00000012`、GICD_TYPER `0x007b040f`、GICD_IIDR `0x0201743b`；INTID 476 不 pending、不 Active。
  板子事后都回到正常启动。

### 2026-12-25 补：板上的 storm

在 develop `6895ff20`（hypervisor 代码与 `7ef47c6a` 相同）上补跑，加同一份不提交的板上补丁；驱动脚本是改过的那份（在任意顺序里找场景行）。
1 次上电跑完 storm、固件复位和 Linux 回归，第 2 次上电没有用。日志 `rk3588-gates/abortrace/board/`（`sum`、`board-storm1-20261224-224130-storm.log`）。

- U-Boot 读数和前两次相同；INTID 476 不 pending、不 Active。场景 30 个 `IRQINJ` 标记按步骤顺序全部出现，storm 日志里没有 FAIL / BUG /
  SError / panic / Stage-2 fault。
- **storm**：VM0 `storm edge sent=4000`，VM1 `got=4000 cpu0=3998 cpu1=2 moves=1468992`：一次不丢、一次不多，没有卡住。
  1,468,992 次改路由写。
- **每次 IROUTER 写的耗时**（VM1 量的，包括陷入、关、等 RWP、写路由、开；CNTFRQ 24 MHz）：最小 14 tick = 0.58 µs，
  平均 21.30 tick = 0.89 µs（1,468,992 次合计 31,289,769 tick，约 1.30 s），最大 189 tick = 7.9 µs；超过 10 µs 的 0 次。
- **固件复位**：storm 之后 VM0 经测试专用的钩子（板上补丁里的 op 4，不提交）请求复位，EL2 打出 `[hv] board copy: PSCI SYSTEM_RESET to firmware`，
  向固件发 PSCI SYSTEM_RESET，板子回到 U-Boot 提示符，没有断电。
- **Linux 回归**（`HV_SEA=1`，`6895ff20` 的 linux_smmu 构建）在同一次上电里跑，rc=0，`both VMs answered`；VM2 reclaim、PMU 采样、SEA 步骤都通过。
- **限度**：4000 次里 3998 次落在 vCPU0，只有 2 次落在 vCPU1（QEMU 上大约 3:1）。所以第二个核上的投递在硬件上几乎没有覆盖到。
  原因是推测，没有证实：VM1 的 vCPU0 跑改路由循环，一直在运行；vCPU1 空闲，而改路由每约 0.9 µs 写一次，比空闲的 pCPU 接住中断
  还快，下一次写之前的「关」把它拉回来，「开」之后落到 vCPU0。投递仍然是恰好一次。
- **这也不说明勘误**：没有丢失、没有卡住，既不能说明这块板有这条勘误，也不能说明没有。

## 已知缺口

- ~~**板上的 storm 没有跑过**：没有 GIC-600 上的改路由证据，也没有板上每次 IROUTER 写的耗时。计划在下一片的上电里跑。~~
  2026-12-25 补：已在板上跑过（见上面「2026-12-25 补：板上的 storm」）。仍有的限度：4000 次里只有 2 次落在 vCPU1，第二个核上的投递几乎没有覆盖到。
- **勘误原文没有拿到**，只有搜索摘要；IIDR `0x0201743B` 对应 r1p6 未对照 TRM 核实，所以板上的版本是否受影响不知道；这块板上没有见过
  勘误发生，QEMU 也复现不了。host 测试只证明了顺序（关 → 写 → 开）和与 bind / unbind 的互斥。
- **直通 SPI 的「交接」仍然没有固定的门禁步骤**：HW 槽 Active 时又来一次 pend、交给物理 pending（`vgic.c` 的 flush）这条路径，
  storm 里走不到。VM0 每次等上一次既不 pending 也不 Active 才 pend；RED 那次带计数的 storm 里 `handoff 0`。
- **guest 的 pending / active 写在 `pt_lock` 外读绑定**：ISPENDR（`vgic_post_run` 里的 `gic_spi_set_pending`）和 ICPENDR（`gic_spi_clear_pending`、
  `gic_spi_clear_active`）用 `vgicd_spi_phys` 无锁读 `pt_phys`；线刚被释放并交给另一个主人时，这次写可能碰到新主人的这条线。
  2026-12-25 补：已修（`622bb873`）。两条写路径逐位先无锁读绑定，非 0 时取 `pt_lock` 再读一次并按它操作物理线，软件 SPI 和 word 0 不取锁；锁序 `vgic_lock` → `pt_lock`，见[spec](../superpowers/specs/2026-12-25-arm-pt-spi-owner.md)。
  同时发现的新缺口：unbind 不撤回原 VM 已装进 LR 的 HW=1 副本；线绑给另一个 VM 之后，原 VM 能经旧 LR 的 pINTID 动到新主人的线：guest 以 EOImode=0 EOI 由硬件直接 deactivate，不陷入；DIR、ICPENDR / ICACTIVER、CPU_OFF 由 EL2 代做，同样提前结束新主人正在处理的中断；旧副本 Active 时再写 ISPENDR 会给新主人送去多余的中断。线绑给另一个 VM 之前无害。读代码所得，没有观察到，留给下一片（`rk3588-gates/ptlr/red/analysis.md`）。
  2026-12-25 补（第二条）：已修（`9487bbe0`）。在 QEMU 和 RK3588 上复现了六种情形（eoir、dir、icactiver、ispendr、icpendr、cpu_off），修复前新主人的中断被提前停用或多收一次；现在 EL2 代做的物理动作先在 `pt_lock` 下核对绑定，`vgic_flush` 在释放之后把旧的 HW=1 项改成软件副本，把线给另一个 VM 之前等旧主人正在运行的 vCPU 确认（否则回可重试的 `HC_EBUSY`），见[报告](2026-12-25-arm-pt-lr-withdraw.md)。
- **`irouter_write` 用普通存储写 `irouter`，读的地方是原子读**：TSan 报数据竞争。AArch64 上对齐的 64 位存储是单拷贝原子的，
  所以在硬件上读不到半新半旧的值，但按 C 的内存模型不对。2026-12-26 补：已修，改为 relaxed 原子存储（d9dd28c1），见[中断状态缺口](../superpowers/specs/2026-12-26-irq-state-gaps.md)第 4 项。
- **`gic_v3.c:124` 改 UART 的 SPI 路由时没有先关它**：那里假定固件交过来时这条线是关着的，没有核实。
- **host 测试里纯自旋的交接**：`vcpu_state_race_test` 在 2 个 CPU 上挂住，`vm_lifecycle_test.c:658` 用的是同样的写法。
- **共用 pCPU 的布局和 Linux 下的 storm 没有进门禁**：都只在 RED 的临时构建或临时 runner 里跑过。
- **板上没有直通的物理 SPI 设备**：RK3588 的 DesignWare 根端口不是一个 pin 一条 SPI，INTA–D 汇总成控制器的 legacy SPI，再由
  `PCIE_CLIENT_INTR_STATUS_LEGACY` 解复用（Linux `pcie-dw-rockchip.c`）；`BOARD_PCIE_INTX` 在 rk3588 上是 0。所以 RTL8125 用
  `pci=nomsi` 走 INTx 不可行，它在 VM1 里走 MSI-X → vITS → LPI。直通 INTx 要连控制器的寄存器一起交出去，不在本片范围内。
- **`run_linux_xvm_test.py` 的外部 abort 步骤**在内核还在打印 oops 时就发下一条命令，回显混进来会误报（`sea_only` 断言）。
  这次 3 次 `make test-linux` 里撞上 1 次。留给下一片。
  2026-12-25 补：已修（`05229f25`），三处中止步骤改成一条命令，见[spec](../superpowers/specs/2026-12-25-linux-gate-abort-race.md)。
