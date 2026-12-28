# vGIC：清除之后仍投递，以及 CPU_OFF 转交的测试缺口

- 状态：完成
- 基线：develop 894b12a4
- 前一片：[vITS 多线程测试](2026-12-27-vits-race-test.md)“已知缺口”3、4、6、7
- 调试记录：[清除之后仍投递](../../debug/2026-12-27-vgic-late-clear.md)
- 实验（一次性，不提交）：`rk3588-gates/vgicclear/arch/`，用例在 `exp/tests/host/exp_cases.inc`，修法草图在 `sketch.diff`

## 结论

**产品有缺陷，已修复。** 以下说的 develop 都是基线 894b12a4，行号也是。**develop 上，ICPENDR 返回之后，被清掉的 SPI 或 SGI 仍可能送达。** 四种交错都已用定向用例确定地复现。
同一条记录还会反过来吃掉清除之后的一次新中断（L1）。

共同原因是 `lr_clr` 这一位记录的寿命。ICPENDR 分两步，都在 `vgic_lock` 内：先在别的 vCPU 上记 `lr_clr`（`vgic.c:964-969`），再逐个清待决集合（`vgic_v3_mmio.c:477-484`）。
副本离开 LR 时，`lr_clr_drop` 看到记录就丢掉副本，**同时把记录取走**（`vgic.c:329-343`，SGI 是 `vgic_sgi.c:124`）。
同一中断如果还有第二个副本，在两步之间又进了 LR，清集合清不到它，kick 时记录也没了。

| # | 交错 | 需要 | 引入 |
|---|---|---|---|
| E1 | vCPU 下线时同一 SPI 有两份：LR 一份、自己集合一份。LR 那份取走记录；扫描把集合那份转交给集合已经清过的 vCPU | 2 个 vCPU | 00b4eec2 |
| E2 | flush 手里拿着被挤出的一份，设备又 raise 一次并完成，然后清除开始。flush 放回时取走记录，下一次 flush 取走新的一份（进 LR，或者拿在手里再放回），清集合落空 | 2 个 vCPU | 上一片之前（3191ccff 已复现） |
| E3 | 同 E2，SGI / PPI（`vgic_sgi_return`、GICR_ICPENDR0） | 2 个 vCPU | 同上 |
| E4 | 目标 vCPU 的 flush 先取走自己的记录，另一个 vCPU 的 CPU_OFF 在自己的记录写上之前把副本转交过来，目标再 flush | 3 个 vCPU | 同上 |
| L1 | 清除之后的新中断，经 CPU_OFF 转交给记录还没执行的 vCPU；它在接 kick 之前 flush，新中断进 LR，kick 按旧记录把它清掉：**丢中断** | 2 个 vCPU，目标 pCPU 在 EL2 里停留几次陷入那么久 | 同上 |

另有三处与同一条记录有关，是写修复和评审时发现的：

| # | 交错 | 后果 | 修复 |
|---|---|---|---|
| R1 | vCPU 1 的 CPU_ON 正在 load，ICPENDR 已在它身上记录、还没清它的集合；`vgic_init` 清空记录，load 的 flush 把旧 SPI 放进 LR | 清除之后仍投递 | `vgic_init` 在 `vgic_lock` 内清空记录 |
| R2（评审） | 清除之后的新 SPI 转交给 vCPU 1，它在接 kick 之前自己也 CPU_OFF；按旧记录丢掉这份 | 丢中断 | `vgic_cpu_off` 先执行记录 |
| R3（评审） | flush 留下记录未执行的 SPI 之后，vCPU 经 CPU_SUSPEND 阻塞；kick 到来时 pCPU 上已是别的 vCPU，不会执行它的记录；CPU_SUSPEND 阻塞后也不再检查待决 | 有待决中断却不醒 | `vcpu_arch_block` 先执行记录，前面加一道全屏障，与 `spi_notify` 的 `dsb` 配对 |

R3 是“flush 跳过记录未执行的 SPI”这条修复带来的，develop 上没有这种跳过。

```mermaid
sequenceDiagram
    participant D as 设备（任意 pCPU）
    participant V as vCPU 1 的 pCPU
    participant G as vCPU 0：写 ICPENDR
    V->>V: flush F1：高优先级挤出 SPI 36，副本 A 在手里
    D->>V: 第二次 raise 完成：副本 B 进 vCPU 1 的集合
    G->>V: ① 记 lr_clr[36]
    V->>V: F1 放回 A：看到记录，丢掉 A，并取走记录
    V->>V: flush F2：B 从集合进 LR
    G->>V: ② 清集合：B 已不在，落空
    G->>V: kick：没有记录，什么也不清
    Note over V: ICPENDR 已返回，guest 仍收到 B
```

### 两次历史失败

| 失败 | 能解释它的 | 不能的 |
|---|---|---|
| 种子 702190，SPI 53（中间版本 f3e6ed07） | E1、E2、测试模型缺口 M1 | E4（VM 只有 2 个 vCPU）；M2（53 不是直通线） |
| `red-long`，SPI 62（修复前代码，62 是边沿直通线） | E2、M1、M2 | E1（那时 CPU_OFF 还不扫集合） |

日志没有记改路由的窗口，**不能断定那两次各是哪一种**。
在 develop 上给测试的锁加随机延时后，400 次里出现 1 次同类失败（种子 1096，SPI 57）：没有与清除重叠的改路由，最后一次 raise 在清除前 1 个 tick 完成。它不是模型误判，形状与 E2 相符（推断）；后来带跟踪的一次失败就是 E2，见“验收前的实验”。

### 测试模型的两处误判

- **M1 改路由**：改路由手里的副本越过一次并发的清除是允许的（`vgic_v3_mmio.c:260-262`）。但测试只留最近结束的一次改路由，而且要等它返回才记；还没返回、或后面又有一次改路由时，会误报。
- **M2 直通线**：`phys_take` 期间换了绑定，新属主那次发送记账在投递之后（测试里已有 `shortcut:` 注释）。

## 每条搬动待决位的路径

“旧副本”指清除开始前已经完成的 raise 留下的副本。修复后的规则：
**记录只由 `vgic_lr_clear_asked`（kick、换入、阻塞、CPU_OFF 开头）、新的 raise（含改路由的再投递）、`vgic_init` 结束；搬动副本的一方只看不取。**

`vgic_lr_clear_asked` 和 `vgic_init` 都在 `vgic_lock` 内动记录，所以不会落在一次 ICPENDR 的两步之间。新的 raise 不拿这把锁，但它与清除重叠时排在清除之后是合法的。

| 路径 | 旧副本能否越过清除 |
|---|---|
| raise（`vgic_inject_spi`、SGI、ISPENDR） | 先撤记录再置位。撤掉的只会是更早的清除；与清除重叠的 raise 排在清除之后是合法的 |
| flush 取走并放进 LR | 取在清集合之前：记录还在，kick 清 LR。取在之后：集合已空 |
| flush 放回、挤出、收回 | 在 `spi_lock` / `sgi_lock` 内看记录。develop 会取走记录（E2、E3）；只看不取，第二份仍被 kick 清掉 |
| CPU_OFF 的 LR 副本与集合扫描 | 看下线 vCPU 的记录。develop 上第一份取走记录，第二份漏网（E1）；只看不取，两份都丢 |
| 转交的后续一跳 | 必须看**最初下线的** vCPU 的记录：它在 CPU_OFF 里，不可能是写 ICPENDR 的那个。中间一跳的 vCPU 可能已重新上线并自己写 ICPENDR，此时它身上没有记录。2026-12-28 补：后续一跳已删除，见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md) |
| 转交到目标之后 | 目标自己的记录还在（E4 修复），kick 清 LR |
| 迟到的 raise 自己转交 | 在这次 raise 的窗口内，与清除重叠，合法 |
| 改路由 | 与清除重叠：已记录的“多一次边沿”，不改。清除之后才开始的：集合里只可能有新中断。2026-12-28 补：已改，整跳在 `vgic_lock` 内，不再多一次边沿 |
| 直通线 | 物理待决在 `pt_lock` 内清；EL2 已应答、还没置位的等于一次重叠的 raise |
| 复位、销毁 | VM 已停、`irq_shut` 已关，集合清零；`vgic_init` 同时清空 LR 和记录 |
| CPU_ON | 待决集合跨 CPU_OFF 保留，同 VM 的别的 vCPU 可以同时写 ICPENDR。develop 上 `vgic_init` 在锁外清空记录，能落在两步之间（R1；本 spec 初稿误写成安全）。现在在 `vgic_lock` 内：要么在记录之前，记录留给 kick；要么在清集合之后，集合已空 |
| 阻塞 | 先执行记录，再 flush、保存 |
| LPI | 没有 ICPENDR。DISCARD / CLEAR / MOVI 与置位、转交都在 vITS 锁内；已进 LR 的按已投递处理 |

## 做了什么

1. **修复**（45ba12ac）：
   - `lr_clr_drop` 和 `vgic_sgi_return` 只看记录，不取走。
   - `take()` 跳过记录未执行的 SPI：它或者即将被清掉，或者是清除之后转交来的，等记录执行之后的那次 flush 再取（L1）。
   - `vgic_init` 在 `vgic_lock` 内清空记录（R1）；`vgic_cpu_off`、`vcpu_arch_block` 先执行记录（R2、R3）。
2. **删掉不需要的代码**（d3a0f37e）：
   - CPU_OFF 时 LR 里的 SPI 一律先放回自己的集合，由后面的扫描统一转交。单独的 `off_hand` + `off_move` 分支删除，缺口 6 的第一处随之消失。
   - `off_move` 里 LPI 的后续一跳删除：LPI 在 vITS 锁内按当前映射置位，之后的 MOVI 会自己搬走它。
   - 后续一跳用最初下线 vCPU 的记录（f_hoprec）**需要，保留**，补用例；注释里“那边的 LR 副本要用它自己的记录”不再成立，改成上表的理由。
3. **测试**（0b10a4eb）：下面的定向用例，M1 / M2 的模型修正，锁上的随机延时，重建 VM 的用例。

**不做**：
- 改路由与清除并发时多一次边沿：维持已记录的行为。
- 给 `lr_clr` 加代数或改结构；不改公开 ABI 和结构体布局。
- 用 `vgic_lock` 包住整个 CPU_OFF：唤醒和 kick 不能在这把锁内做，改动更大。
- 只剩测试在用的 `vits_lpi_vcpu`：不在本片删除。

## 验收条件

定向用例放进 `vgic_race_test.c`，A9 放进 `vm_vgic_race_test.c`。A1–A5 在 develop 上必须 FAIL，A6–A9 在 develop 上 PASS，靠变异证明有效。
“不在”指既不在任何 vCPU 的待决集合，也不在 LR；检查前先让目标接完 kick。

| # | 布置 | 断言 | 怎样会假通过 | 必须被杀死的变异 |
|---|---|---|---|---|
| A1（E1） | SPI 36 在 vCPU 1 的 LR；改路由到 vCPU 0；按旧路由再 raise 到 vCPU 1；vCPU 0 写 ICPENDR，清到 vCPU 1 的 `spi_lock` 时插入 vCPU 1 的 CPU_OFF | 36 不在 | 下线的 vCPU 号小于目标：目标的集合后清，掩盖缺陷 | drop 取走记录 |
| A2（E2） | 两个线程分步：F1 写 LR 时停下；另一线程 raise 完成，再写 ICPENDR，停在清集合的 `spi_lock`；F1 走完、再 flush 一次；放行 | 36 不在 | F2 时没有空位或优先级不够，第二份没进 LR：清除前把 36 改成最高优先级 | 同上 |
| A3（E3） | 同 A2，SGI 3 与 GICR_ICPENDR0，停在 `sgi_lock` | SGI 3 不在 | `sgi_lock` 是 static，钩子没落上：先学到锁地址，并断言落上 | `vgic_sgi_return` 取走记录 |
| A4（E4） | 3 个 vCPU，vCPU 1 写 ICPENDR，在它改自己 LR 时插入：vCPU 0 flush、vCPU 2 CPU_OFF、vCPU 0 腾出一个 LR 再 flush | 36 不在 | vCPU 0 没有空 LR，副本留在集合里被清掉 | drop 取走记录 |
| A5（L1） | vCPU 0 清 36（kick 不接），再 raise 36，改路由到 vCPU 1，CPU_OFF；vCPU 1 先 flush 再接 kick | 36 **在** vCPU 1 | 先接 kick 再 flush，在 develop 上也通过。不要断言第一次 flush 后 36 在 LR：修复后它在集合里等 kick | `take()` 不跳过 |
| A6（f_hoprec） | 3 个 vCPU：vCPU 0 下线，转交给 vCPU 1 时它改路由到 2 并下线；第二跳停在 vCPU 2 的 `spi_lock`：vCPU 1 重新上线并自己写 ICPENDR | 36 不在 | 由 vCPU 2 写 ICPENDR：vCPU 1 也有记录，变异存活 | 后续一跳用中间 vCPU 的记录 |
| A7（缺口 6，SPI） | 同 `case_off_hands_past_off`，但 36 在下线时仍在 LR | 36 到 vCPU 2，不滞留在 1 | 36 先被挤回集合，走成老路径：断言下线前在 LR | develop 上去掉 LR 分支的后续一跳；修复后，`off_move` 只走一跳 |
| A8（缺口 6，LPI） | 3 个 vCPU 且有 vITS：LPI 在 vCPU 0 的 LR，MOVI 到 1，vCPU 0 下线，转交时 vCPU 1 也下线；vCPU 2 再 MOVI 到 2 | 先在 vCPU 1 的集合，MOVI 后到 vCPU 2 | `cfg3` 没有 `load_order` 和内存，vITS 不存在，扫描被跳过：断言第一步确实在 vCPU 1 | CPU_OFF 不扫 LPI；MOVI 不搬待决位 |
| A9（缺口 7） | 接在 `case_raise_after_destroy` 之后：create、start、绑定、使能，触发 `ptdev_irq` | 中断进了 vCPU 0 的 LR | 测试自己看 `irq_shut` 后再注入，或只看 `ptdev_irq` 返回值（关着也返回 true） | `create_locked` 不放开 `irq_shut` |

随机轮：

- **A10 模型**：清除时判断是否与改路由重叠（开始数、结束数比较），结果随清除一起记下，不再只留最近一次；直通线路被改绑时，由测试的 raise 钩子记到真正收到边沿的 VM 上，刚释放的 VM 收到的边沿不算丢。
  假通过：放宽过头，把真缺陷也放过去。所以 drop 取走记录的变异下，A1–A4 仍须 FAIL；失败时要打印重叠标志和改路由窗口；现有的 `VGICRACE_TRACE` 环没有同步，打印时会被 TSan 中断，跟踪时用 `TSAN_OPTIONS=report_bugs=0`。
- **A11 延时**：锁钩子里平均每 10 次加锁睡约 20 µs，环境变量可关（默认是否打开，由测试专家按 host-test 耗时定，写进报告）。目标是最终代码 100000 步、1 轮，1000 次 0 失败。
  假通过：随机轮抓 E2 的概率很低（见下），**0 失败不能当作修好的证据**，证据是 A1–A5。
  实际默认：平均每 100 次加锁睡一次（`VGICRACE_DELAY`，0 关闭）。

每个用例都要断言钩子落上。TSan 下全部无数据竞争。

## 验收前的实验（草图，不是最终代码）

定向（`exp/` 里 `dev8`、`fix8`、`old`）：E1–E4、L1 在 develop 上失败，加草图后全部通过；上一片之前的 `vgic.c` 上，E2–E4、L1 失败，E1 不失败。A6–A9 表中的变异都被杀死。不跳过的草图（`fix`）仍然 L1 失败。
草图下 `vgic_race_test` 原有定向用例、`vgic_fuzz_test`、`vgic_mmio_test`、`vgic_sgi_test`、`vits_test` 通过（`vgic_sgi_test` 要加一个桩）。

随机轮（100000 步 × 1 轮）：

| 代码 | 模型 | 延时 | 失败 |
|---|---|---|---|
| develop | 原来的 | 每 40 次锁 | 1 / 400（种子 1096） |
| develop | 修正后 | 每 40 次锁 | 0 / 400 |
| develop | 修正后 | 每 10 次锁 | 3 / 700（种子 5077、5242、5684） |
| 草图（`fix2`） | 修正后 | 每 10 次锁 | 0 / 700 |

3 / 700 对 0 / 700 的差别不足以单独证明修好。

另一次带跟踪的运行（`arch/e2-random.trace`，SPI 32）里能看到完整的 E2：vCPU 1 在 50206 接 kick（F1），vCPU 0 在 50216 再 raise 一次，50220–50224 清除，vCPU 1 在这中间（50222）又接一次 kick（F2）。清除返回后，vCPU 0 在 50229 改路由，搬到了本应清掉的副本，50634 送达。
F1、F2 手里拿的是哪一份由代码推出，跟踪里没有直接记录。

## 结果

RED（测试提交修订前，develop 代码，只跑定向用例）：50 次，A1–A5 每次都失败，共 5 条 FAIL（`red/out/dev50.txt`；绑在 1 个 CPU 上同样 50 次，`dev50-1cpu.txt`）。

R1 的定向用例：`vgic_init` 在锁外清空记录时失败，在锁内时通过（`green/initcase/out.txt`）。
R1–R3 现在都有提交的定向用例：`case_clear_in_init`、`case_send_after_clear_then_off`、`case_send_after_clear_blocks`。develop 上连同 A1–A5 共 7 个定向用例失败。
R2、R3 早先的临时用例（`green/m14.txt`）：修复后 R2 送达；R3 在去掉阻塞前那一步时停在 BLOCKED，36 待决而不在 LR，加上后被唤醒，36 在 LR。

| 最终运行 | 规模 | 结果 |
|---|---|---|
| 定向用例重复 | 正常 50 次，绑 1 个 CPU 50 次 | 0 失败 |
| `vgic_race_test` 随机轮 | 100000 步 × 1 轮：每 10 次锁延时 700 次，默认延时 200 次；另在 2 个 CPU 上跑默认规模 100 次 | 0 失败 |
| `vm_vgic_race_test` | 默认规模 100 次 | 0 失败 |
| 变异 | 11 个（`red/out/directed3.txt`） | 全部由各自的定向用例杀死 |
| 植入（随机轮），旧测试 / 新测试，各 60 次 | drained、itslock、offactive、清除从不记录、nounlink | 36/35、59/60、28/35、60/60、54/48；nounlink 加到 200 次为 169/176 |

## 验证

- 构建：qemu_virt（每个提交）、RK3588、x86 SVM / VMX 都是 0 警告，arch 边界检查 PASS。host-test：前两个提交和最终提交单独通过。
- D 上门禁：和 [Stage-2 竞态测试](2026-12-27-stage2-race-test.md)共用一次门禁（0b10a4eb，树 6e6856f0，基线 894b12a4，QEMU 11.1.4，`rk3588-gates/stack2/`）：全部 PASS，没有重跑。`make test`；`make test-linux` 2 次，VM1 重启后内存恢复 4.7 / 4.5 s；长跑 1801 s；host-test 109 PASS；OP-TEE `tee`、`dm_tee`；x86 SVM / VMX 的 `test-x86-linux`。
- RK3588（d5612a78，1 次上电）：常规回归 PASS；直通网卡的 MSI-X 绑到 vCPU1 后下线、上线 12 次，没有中断滞留（每次下线期间 106–110 个由 vCPU0 接手）。板上不要求重现 E1–E4。

## 已知缺口

1. **剩下的窗口：丢一次新 SPI**。vCPU v 在 `vgic_cpu_off` 开头执行完记录之后、自己把这个 SPI 转交出去之前，别的 vCPU 要做完三件事：写 ICPENDR（在 v 上记录），SPI 再来一次，再由一个也在下线的 vCPU 把它转交到 v 的集合。v 随后取到它，会按记录丢掉。
   v 扫过集合之后同样会发生：扫描只记下哪些字非空，取的时候才读位。
   Linux 走不到（推断）：它一次只下线一个 CPU，不会有两个 vCPU 同时在 CPU_OFF 里转交。要堵上，得把记录从一位改成代数。
   2026-12-28 补：host 上已复现，**接受**。它至少要 3 个 vCPU，现有静态配置都是 2 个。另一种堵法是每次转交整跳都在 `vgic_lock` 内，列入后续，见[遗留缺口分诊](2026-12-28-irq-lifecycle-leftovers.md) 1a。
   2026-12-28 再补：**已修**，用的就是整跳在 `vgic_lock` 内（6ce225dd），见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md)。`off_hand` 和用例 `case_clear_later_hop` 已删除。
2. **弱内存序**：TSan 只看 happens-before。`vcpu_arch_block` 的屏障配对靠代码推理，没有测试。host 测试也不编译 `guest/vm.c`：去掉产品里 `vcpu_arch_block` 的那次调用，没有用例会失败。
   2026-12-28 补：后半已补。vGIC 部分移到 `vgic_block`，host 测试直接调它；去掉其中任何一步，或移动屏障，都有用例失败。屏障的强度仍没有测试。见[唤醒与使能的内存序](2026-12-28-sched-wake-order.md)。
3. **改路由与清除并发**：仍可能多一次边沿，已记录的行为。
   2026-12-28 补：**接受**，与第 1 条同一个后续（[遗留缺口分诊](2026-12-28-irq-lifecycle-leftovers.md) 1b）。
   2026-12-28 再补：**已修**，同第 1 条。
4. **转交的跳数上限**不变，现在只对 SPI（`ponytail:`）。
   2026-12-28 补：**接受**，每一跳都要碰上一次改路由和一个正在下线的 vCPU（[遗留缺口分诊](2026-12-28-irq-lifecycle-leftovers.md) 1c）。
   2026-12-28 再补：上限已不存在，SPI 也只搬一次，同第 1 条。
5. **LPI / SGI 可能漏唤醒**（原有，由代码推出）：发送方置待决后只有 `dsb ishst`，它不约束随后 `sched_wake` 对目标状态的读；目标恰好在进入 CPU_SUSPEND 时，两边可能都看不到对方。SPI 由 `spi_notify` 的 `dsb ish` 挡住。留给下一片。
   2026-12-28 补：**不成立**。双方在同一把锁里写和取待决集合，已经足够；`dsb ishst` 也约束随后的读（DMB ST 才不约束）。查的过程中找到另外三处，见[唤醒与使能的内存序](2026-12-28-sched-wake-order.md)。
