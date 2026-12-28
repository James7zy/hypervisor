# 收拢中断状态的已知缺口

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

前几片记下了几条缺口，单个都小，根因相近：Guest 看到的中断状态，在并发或拆除时可能差一次。

范围锁定为以下各项，过程中新发现的记成已知缺口：

1. vUART 与虚拟看门狗的脉冲不经 `irq_shut`：VM 拆除期间产生的脉冲可能留给下一个 Guest。
2. vGIC 读 pending 位图时的一位遗漏（`vgic.c`，读侧与注入并发）。
3. `ICPENDR` 写入时 `was` 快照的局限：清除与同时到达的中断。
4. `IROUTER` 的普通存储与别处的原子读不匹配。
5. `SYSTEM_OFF` 扫除静态 VM 时的窗口。

## 方案（RED 核实后定稿）

逐项先回答三个问题：Guest 实际会看到什么，真实 Linux 会不会遇到，修复代价多大。架构规范允许的行为不算缺陷，改成注释说明。
能复现的写成 host 失败测试；修复沿用现有的锁和闸门，不加新锁。

时间盒：RED 一轮、修复一轮、评审补充一轮。

## 验证

host 测试、ARM 全套门禁、x86 门禁（1 涉及公共代码）、RK3588 回归。

## 结论一览

依据 RED 的核实（`rk3588-gates/irqgap/red/scope.md`）。GIC 指 IHI 0069，Linux 指门禁内核 6.12.103 的源码。

| # | 原文出处 | 结论 | 处理 |
|---|---|---|---|
| 1 | [hypercall 随机测试](2026-12-26-hypercall-fuzz.md)已知缺口 8 | 真实缺陷：VM 之间的状态泄漏 | 修：走 `irq_lock` / `irq_shut` 闸门 |
| 2 | [直通 SPI 换主](2026-12-25-arm-pt-spi-owner.md)已知缺口 2；[撤回 LR](2026-12-25-arm-pt-lr-withdraw.md)已知缺口 8 | 原文的跨 VM 读法已由 9487bbe0 关闭；剩下的漏读属于已接受的“一次读可能滞后” | 只改注释 |
| 3 | 直通 SPI 换主「决定」与已知缺口 3；`vgic_v3_mmio.c` 的 `shortcut:` | 真实，只影响本 VM 自己的线，已有记录 | 保留注释，不改 |
| 4 | [直通 SPI 改路由报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)已知缺口 | 真实：C 内存模型下的数据竞争；硬件上读不到半新半旧的值 | 修：一行原子存储 |
| 5 | 撤回 LR 的 spec 已知缺口 4 与[报告](../../reports/2026-12-25-arm-pt-lr-withdraw.md) | 真实，读代码得出；窗口只有一次 IPI | 只加 `shortcut:` 注释 |

## 1. vUART 与看门狗的脉冲不经 `irq_shut`

**原文**：“`vuart.c`、`vwdt.c` 的 `virq_pulse` 没有走这道门，拆除期间仍可能打进 VM。后果是下一个 Guest 多收一次边沿中断。”

**哪些脉冲能和拆除并发**（发脉冲时都已放掉设备锁）：

| 位置 | 上下文 | 能否与拆除并发 |
|---|---|---|
| `vuart.c` 的 MMIO、PIO handler | 本 VM 的 vCPU 陷入 | 不能：拆除要求先暂停并静默，这时没有 vCPU 在陷入里 |
| `vuart_rx` | 物理串口 RX 中断（arm64 固定在 pCPU0，x86 在 `uart_16550.c`），目标是持有焦点的 VM | **能**：Service VM 在别的 pCPU 上复位或销毁持有焦点的 VM 时 |
| `vwdt_fire` | hv_timer 中断，在该 VM 某个 vCPU 的 pCPU 上 | **能**：静默之后那个 pCPU 在调度循环里空闲，定时器照样打进来；`vm_any_vcpu_on` 要到 `vcpus_off` 之后才为假 |
| `vwdt.c` 的 MMIO handler | vCPU 陷入 | 不能 |

**交错**（`vm_reset`）：
1. RX 中断或 `vwdt_fire` 在设备锁下算出要发脉冲，然后放锁；
2. 另一个 pCPU 上的 `vm_reset` 置 `irq_shut`，`vcpu_arch_destroy` 清空各 vCPU 的 pending 集合；
3. 脉冲经 `vgic_inject_spi` 在 pending 集合里置位；
4. 置上的位活过了拆除：`vgic_init` 不碰 pending 集合。

**Guest 看到什么**：重启后的 Linux 在 pl011 / sp805 打开中断时多收一次中断，读状态寄存器什么也没有，返回 IRQ_NONE。线不会一直有效，也碰不到别的 VM。
x86 上 `vcpu_arch_reset` 复位 vLAPIC 和 vIOAPIC，之后来的边沿打在已屏蔽的管脚上，看来会被丢弃（没有逐行核实）。

**修复**（6b0f1ee6）：`vuart_rx` 与 `vwdt_fire` 在 `irq_lock` 下发脉冲，而且只在 `!irq_shut && vm_any_vcpu_on(m)` 时发。
- 这是 DM 的调用和直通中断已经在用的同一道闸门，锁序相同（`irq_lock` → virq → vGIC），不加新锁。
- 两处都在中断处理函数里、已放掉设备锁时取 `irq_lock`，所以从不在开中断时取，也不嵌套。
- 拆除期间到达的字节由拆除的 `vuart_reset` 丢掉；之后到的留在 FIFO 里，等下一个 Guest 打开中断。
- 两个 MMIO handler 不改：它们不会与拆除并发。
- `vwdt_fire` 的注释原来说“返回之前 VM 不可能被静默”，不对：暂停会等它返回，静默之后空闲的 pCPU 照样收这个定时器。注释已改正。

```mermaid
sequenceDiagram
    participant R as pCPU0：RX 中断 / vwdt_fire
    participant S as Service VM 的 pCPU：vm_reset
    Note over R,S: 修复前
    R->>R: 设备锁下算出要发脉冲，放锁
    S->>S: 置 irq_shut；vcpu_arch_destroy 清空 pending 集合
    R->>R: virq_pulse：pending 集合里置位
    S->>S: vcpus_off、vgic 复位、vuart_reset / vwdt_reset
    Note over S: 置上的位留给下一个 Guest
    Note over R,S: 修复后
    S->>S: 取 irq_lock 置 irq_shut
    R->>R: 取 irq_lock：irq_shut 为真，不发脉冲
    S->>S: 清 pending 集合、vcpus_off、复位设备
    Note over S: 下一个 Guest 打开线时没有多余的中断
```

## 2. vGIC 读 pending 位图时的一位

**原文**：“`vgic_spi_state` 无锁读绑定：最坏让 guest 读到新主人那条线的 1 位 pending 状态，不产生任何动作。”撤回 LR 那一片复述为“最坏漏 1 位”。

**两种读法**：
- **读到新主人的位（原文那种）：已经关闭**。线要交给另一个 VM，`drained()` 得等原主人每个当前 vCPU 确认；读者正在陷入里，它的 pCPU 屏蔽着中断，不会确认，assign 只能拿到 `HC_EBUSY`。
  唯一的例外是这个 vCPU 恰好被 SYSTEM_OFF 扫成 OFF（第 5 项）；那时 Guest 最多运行到 kick 落地为止，就是第 5 项的窗口：一次释放加一次分配要落在一次 IPI 之内，实际碰不到。
- **漏读：存在**。交错：读完 pending 集合之后、读物理 pending 之前，线所在 pCPU 上的 EL2 先 IAR（物理线由 pending 变 active），再把它放进 pending 集合；这次读两边都没看到，返回 0。
  在 IAR 和放进集合之间它两边都不在，所以调换读的顺序也关不掉。反方向还有 `vgic_flush` 把 pending 交还物理线。

**Guest 看到什么**：一次读 ISPENDR 漏掉一个正在投递的直通 SPI，下一次读就能看到。

**结论**：严格说虚拟中断一直是 pending，读到 0 不对；但它与函数注释已接受的“一次读可能滞后，轮询下一次就追上”同属一类。
Linux 6.12 的核心代码不读 SPI 的 pending（`__synchronize_irq` 读的是 ACTIVE），GICv3 驱动只在 `irq_get_irqchip_state(PENDING)` 时读 ISPENDR，直通 SPI 上没有已知调用者（全树 grep 没有跑完）。
不修、不写测试；6b0f1ee6 在 `vgic_spi_state` 的注释里补上漏读的情形和跨 VM 读法为何已关。

## 3. `ICPENDR` 的 `was` 快照

**原文**：“若该线在两步之间被释放又绑回同一个 VM，`was` 属于旧绑定，可能提前 deactivate 新绑定 pend 的副本，只影响本 VM 自己的线（level 线会再收到一次）。”

**交错**（写 ICPENDR：先清软件 pending 得到 `was`，再在 `pt_lock` 下重读绑定，清物理 pending，`was` 为真时清 active）：
- 没有换绑：`was` 为真说明 EL2 已 IAR，线一直 active，GIC 不会再交付同一个 INTID；其间的新边沿只让线变成 pending+active，随后被清掉，等价于“这次写在边沿之后”。
- 正在投递（IAR 之后、放进集合之前）：`was` 为假，中断留下，等价于“边沿在这次写之后才到”。
- 所以 `was` 只在“释放后又绑回同一个 VM”时过期，原文的限度准确。

**Guest 看到什么**：自己那条电平线被提前 deactivate，设备还拉着线，就多投一次；处理函数读设备发现已处理完。GIC 本来允许多余的中断。

**结论**：Linux 只经 `irq_set_irqchip_state(PENDING, false)` 写 ICPENDR，核心代码不调用；还要 DM 在同一次写的过程中把线释放再绑回。保留现有 `shortcut:` 注释，不修、不写测试。

## 4. `IROUTER` 的普通存储

**原文**：“`irouter_write` 用普通存储写 `irouter`，读的地方是原子读：TSan 报数据竞争。”

**交错**：pCPU1 上的 Guest 写 IROUTER（持 vGIC 锁），同时 pCPU2 上的直通中断在投递路径（`vm_arch_virq_route` → `vgicd_spi_target`）无锁原子读路由。
其余普通读都在 vGIC 锁下；`regs_reset` 的 memset 在拆除期间，那时已没有投递。

**Guest 看到什么**：在途的中断去往旧目标或新目标，两者 GIC 都允许。AArch64 上对齐的 64 位存储是单拷贝原子的，读不到半新半旧的值。

**修复**（d9dd28c1）：`__atomic_store_n(..., __ATOMIC_RELAXED)`。relaxed 够了：读者不从这次写里取别的东西。
不写失败测试，只有 TSan 看得出来；这次重建 TSan 版 `vgic_mmio_test` 失败（`unexpected memory mapping`，关掉 ASLR 后又报 nested bug），证据仍引用 e5f044c3 那次的 TSan 报告（3 处）。

## 5. `SYSTEM_OFF` 扫除时的窗口

**原文**：“被 SYSTEM_OFF 扫为 OFF 的 vCPU，从 OFF 发布到 kick 落地之间（大约一次 IPI）guest 可能还在运行，`drained` 已经把它当作确认过。最坏是新主人一次中断被提前停用。”

**交错**：
1. VM A 的 vCPU1 在 EL1 运行，HW=1 的 LR 里有物理线 P；
2. A 的 vCPU0 执行 SYSTEM_OFF，`vm_guest_stop` 把 vCPU1 置成 OFF，再 kick；
3. kick 落地之前，Service VM 完成 release(A, P) 与 assign(B, P)，`drained` 看到 OFF 就跳过 vCPU1；
4. B 的设备触发 P，A 的 Guest 以 EOImode=0 EOI，硬件 deactivate P，B 正在处理的中断提前结束。

**Guest 看到什么**：B 的一次中断被提前停用。两个 hypercall 加一次设备中断都要落在一次 IPI 的延迟（µs 级）里，A 的 Guest 还得正好在那时 EOI；DM 也不会在 VM 关机的同时把它的线交出去。实际碰不到。

**结论**：
- 只改 `drained` 的条件不行：静态亲和下，OFF 的 vCPU 一直是它那个 pCPU 的当前 vCPU，“OFF 且不是当前 vCPU”会让 assign 一直 EBUSY。
- 正确的修法要加每 vCPU 的“已离开硬件”标志：kick 处理和运行循环看到 OFF 时置位，load 时清掉，`drained` 对 OFF 的当前 vCPU 检查它，配一道屏障。代价超过收益。
- 不修；6b0f1ee6 在 `drained()` 写了 `shortcut:` 注释：窗口有多大，以及重新设计的触发条件（线能在 µs 内自动换主，或 DM 在 Guest 关机时搬线）。
- 2026-12-28 补：**已修**（5dbcab2e），用每 vCPU 的标志，但由停机方置位、运行循环清掉，只碰停机路径；`shortcut:` 注释已删。见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md) R2。

## 测试

- `vuart_test`（PL011 与 16550 两个构建）和 `vwdt_test`：
  - 脉冲必须在持 `irq_lock` 时发出（fake `virq_pulse` 记下锁是否被持有）；
  - `irq_shut` 置位时不发；
  - `vuart_test` 另验：所有 vCPU 关掉（复位后还没启动）时不发。它补了可设置的 fake `vm_any_vcpu_on`。
- 第 2、3、4、5 项不写测试，理由见各节。

## 结果

提交（在 e756db2a 上）：
- `6b0f1ee6 [device_virt][fix] dm: no vUART or watchdog pulse during a VM teardown`
- `d9dd28c1 [arch][fix] arm64: store a guest's IROUTER write atomically`
- `c1e2ced0 [tests][test] dm: no vUART or watchdog pulse while a VM is torn down`

结果：
- **RED**：vuart、vuart16550、vwdt 各 2 条 FAIL，vwdt_esb 不受影响；`make -i host-test` 其余 91 个 PASS。
- **三个提交上** `make host-test` 都是 99 个 PASS。最终：
  - vuart：PL011 `899`、16550 `991` 条断言（修复提交上 894、986）；
  - vwdt：`83` 条断言（修复提交上 76），vwdt_esb `123` 条；
  - `vgic_mmio PASS (405210 assertions)`。
- **构建**：arm64 qemu_virt、qemu_virt release、rk3588，x86 svm、vmx，5 个配置无错误、无警告；arch boundary 检查通过。

### 变异（`green/mutants.txt`）

| 变异 | 结果 |
|---|---|
| V1 `vuart_rx` 在锁外发脉冲 | 两个 vuart 构建都抓到 |
| V2 `vuart_rx` 不看 `irq_shut` | 抓到 |
| V3 `vuart_rx` 不看是否有 vCPU 在线 | 第一次存活；fake `vm_any_vcpu_on` 改成可设置后抓到 |
| W1 `vwdt_fire` 在锁外发脉冲 | `vwdt_test` 抓到 |
| W2 `vwdt_fire` 不看 `irq_shut` | 抓到 |
| W3 `vwdt_fire` 发脉冲时不看是否有 vCPU 在线 | **存活** |
| R1 `irouter_write` 改回普通存储 | **存活**：只有 TSan 看得出，见第 4 项 |

W3 存活是等价的：`vwdt_fire` 在设备锁下算 `act` 之前已经查过 `vm_any_vcpu_on`，单线程测试里两次检查之间状态不会变。

### 门禁、上板与评审

- D，全部通过：`make test`、`make test-linux` ×2、`make test-x86`、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`。
  静态 VM1 的看门狗复位、VM1 重启期间在控制台输入，行为都与之前相同。DM、dtb、镜像不变。
- RK3588（1 次上电）：Linux 回归通过。VM1 重启期间一直在控制台输入，第一个提示符照常应答；启动完成前敲的 9 行没有进到 shell，也没有回显。
  板上没有用旧 hypervisor 做过同样的对照，不能断定这与本片无关；QEMU 上启动期间的输入前后都能到达。
  2026-12-26 补：下一片上板时再看，拆除之后敲的行 hypervisor 没有计到丢弃，Linux 的串口驱动也没有收到，推断是 Linux 启动时清掉的；hypervisor 只丢拆除期间敲的，这是设计。
- 独立评审：PASS，没有 Major 或 Minor；第 2、3、5 项的结论经复核成立，三处注释措辞已改（二进制不变）。

## 已知缺口

1. **SYSTEM_OFF 的窗口**（第 5 项）：约一次 IPI，代码里有 `shortcut:` 注释和重新设计的触发条件。
   2026-12-28 补：复核后仍**接受**。host 上复现了前半：OFF 发布后 assign 返回 0，旧 LR 仍是 HW 链接；中断被提前停用仍是推断。见[遗留缺口分诊](2026-12-28-irq-lifecycle-leftovers.md)第 4 项。
   2026-12-28 再补：**已修**，见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md) R2。
2. ~~**拆除期间 `vwdt_fire` 的复位分支**~~（RED 新发现，读代码所得，未复现）：
   - 交错：第二次到期时 `vwdt_fire` 在设备锁下看到有 vCPU 在线，算出 `VWDT_RESET`；放锁后另一个 pCPU 的拆除走到 `vcpus_off`，它把 `stopping` 清成 0；然后 `vwdt_fire` 调 `vm_guest_stop`，把 `stopping` 又置成 1，并发出一次 GUEST_RESET 事件。
   - 后果：复位之后再启动的 VM 带着 `stopping` = 1，PSCI CPU_ON 一律失败，只有一个 vCPU；DM 还会收到一个多余的 GUEST_RESET 事件。
     destroy 之后重建的 VM 一般不受影响：`create_locked` 也调 `vcpus_off`，会再清一次；除非 `vm_guest_stop` 落在 create 之后。
   - 窗口：~~µs 级~~，从放掉设备锁到 `vm_guest_stop`。2026-12-26 补：中间还有一次同步写 UART 的 `printk`，窗口是毫秒级（估算，未实测）。
   - 候选修法：在同一道闸门下决定复位（`irq_lock` 下 `!irq_shut` 才调 `vm_guest_stop`），或在 VM 启动时清 `stopping`（复位之后的启动不经过 create）。
   - 2026-12-26 补：已修，用的是第一个候选：`vwdt_fire` 在同一段 `irq_lock` 里判定、发脉冲、请求复位，`printk` 挪到放锁之后，见 [Guest 停机竞态](2026-12-26-guest-stop-race.md)。
3. 第 1 项在 x86 上的后果没有逐行核实；闸门是公共代码，两种架构一起生效。
4. 第 4 项的 TSan 证据引用的是旧报告：本机的 TSan 构建这次起不来。
5. `vgic_spi_state` 没有链接 `vgic.c` 的 host 测试；以后要给第 2 项写竞态测试，需要新建一个测试工程。
