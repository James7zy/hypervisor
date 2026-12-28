# EL2 等硬件都要有上限

- 状态：已实现，独立审查、共用门禁与 RK3588 都通过
- 基线：develop 5c5f6155，行号都是基线的（合入前的基线 e90e4bdf 没有动 arm64 代码）；路径省略 `hypervisor/`，`A/` 是 `arch/arm64/`
- 来源：[中断投递的遗留缺口](2026-12-28-irq-lifecycle-leftovers.md) 的缺口 3a、3b（后续 1）；后续 2 只复核，由[单独一片](2026-12-28-vtimer-group-off.md)处理
- 提交：40c38332（修复）、dbe0e8bf（测试）
- 实验（一次性，不提交）：`rk3588-gates/hwwait/arch/exp/`：草图 `sketch.diff`、`t.c`
- 日志：`rk3588-gates/hwwait/` 的 `red/`、`green/`，审查 `review.md`；共用门禁与真机 `rk3588-gates/stack6/` 的 `gate/`、`board/`

## 结论

1. arm64 产品代码里，等硬件而没有上限的有 **3 类、5 处循环**：GICD 的 RWP 一处，redistributor 唤醒两处，UART 发送两处。
2. **修前三处**：共用一个 10 s 上限的等待，用体系计数器计时；到期打印一行 `BUG`，本 pCPU 停机，与 `its_send` 相同。
3. UART 接受，ITS 和 SMMU 已有上限，不动。
4. 没有 guest 能让前三处变长，这是对坏硬件的诊断能力，不是隔离漏洞。
5. VENG1 关着时的时钟（后续 2）复核属实，但改法要推翻 ADR-0013 的一条决定，**由[单独一片](2026-12-28-vtimer-group-off.md)处理**。

证据等级：**实验** = host 上编译产品源文件跑出；**读** = 读代码；**推断** = 没有观察到。

## 等待清单

| 等什么，在哪 | 上限 | 到期 | 持有的锁 | guest 或坏设备能拖长吗 | 裁定 |
|---|---|---|---|---|---|
| **RWP**，`A/irq/gic_v3.c:186`，由 bind、unbind、改路由调用（`A/vgic/vgic_v3_mmio.c:334`、`:356`、`:253`） | **无** | — | `pt_lock`；bind、unbind 还有 `ptdev_lock` | guest 写 `IROUTER` 能让它发生，不能让它变长；只有 GIC 坏了才会 | **加上限，停机** |
| **redistributor 唤醒**，`A/irq/gic_v3.c:71`、`A/cpu/secondary.c:83` | **无** | — | 无 | 只在启动时 | **加上限，停机** |
| UART 发送，`drivers/uart/dw8250.c:38`、`pl011.c:51` | **无** | — | `print_lock` | 不能：寄存器页不映射给 guest | 接受，见下 |
| ITS 命令队列，`A/irq/gic_its.c:121` | 1 亿次读，或 Stalled | 打印，停机 | `its_lock`、`ptdev_lock` | 不能 | 已够 |
| ITS 静默，`gic_its.c:177` | 100 万次读 | 打印，不用 ITS | 无，启动时 | — | 已够 |
| SMMU 命令同步，`A/iommu/smmuv3.c:121` | 1 亿次读，或错误位 | 打印，停机 | IOMMU 表锁 | 设备没有 ATS，不能（推断） | 已够 |
| SMMU `CR0ACK`，`smmuv3.c:138` | 100 万次读 | 打印，不做 DMA 直通 | 无，启动时 | — | 已够 |
| SMMU `GBPA`，`smmuv3.c:209` | 100 万次读 | **不打印，继续** | 无，启动时 | — | 不会卡死；已知缺口 1（后来已修） |
| DWC iATU，`A/guest/pci_dwc.c:53` | 5 次读 | 打印，总线留空 | 无，启动时 | — | 已够 |
| RK3588 PCIe 链路，`A/board/rk3588/pcie_link.c:66`、`:159` | 计数器，共 1 s | 打印，总线留空 | 无，启动时 | — | 已够 |
| PCI 功能复位，`common/pci/pci_vdev.c:763`、`:825`、`:834`、`:985` | 计数器，每个功能约 1.8 s | 打印，不再分给别的 VM | VM 的 lifecycle 锁 | 坏设备能拖到上限；反复重启的 guest 有限流 | 已够，代码里已有注释 |
| PSCI `CPU_ON` | 同步 SMC，之后没有人等 `online` | 返回错误就打印 | 无 | 固件是可信的 | 已够 |
| OP-TEE 调用，`A/vmexit/optee_med.c:447` | 由 OP-TEE 决定 | — | 无自旋锁（读） | OP-TEE 是可信的 | 接受 |
| 定时器 | 没有等待循环 | — | — | — | — |
| TLB、cache 维护（`dsb`） | 体系保证完成，软件加不了上限；循环次数由长度决定 | — | — | — | 接受 |
| 等别的 pCPU：自旋锁、`on_claim`（`common/vm/vm_lifecycle.c:517`）、`sbuf` 的 `busy`（`debug/sbuf.c:182`） | 对方临界区的长度 | — | — | 对方停机后会一直转，但停机的那个已经打印过 | 接受 |
| 暂停确认、`ptdev_settle`、kick | EL2 不原地等：返回 `EBUSY` 或回到调度循环 | — | — | — | 已够 |

1 亿次读在 RK3588 上约几十秒，在 QEMU 上可能更久（推断）。是次数不是时间，但有限而且会打印，不为统一而改。

**UART 为什么接受**：到期后唯一能报告的通道就是它自己；丢字符会让门禁日志不可信。QEMU 的 PL011 在写寄存器时同步送出，除回环外不置 TXFF；RK3588 的 UART2 只有 EL2 能碰。重新考虑的条件：某块板把 UART 的时钟或复位交给 guest，或打开了硬件流控。

## 设计

`A/irq/gic_v3.c` 加一个文件内函数和一个导出函数，其余是替换：

```c
#define GIC_WAIT_S 10U
static void wait_clear(unsigned long reg, u32 bit, const char *what);  /* 清零就返回，到期不返回 */
void gic_rdist_wake(u32 cpu);   /* 清 ProcessorSleep，再 wait_clear(ChildrenAsleep) */
```

- `gic_spi_disable` 的循环换成 `wait_clear(…GICD_CTLR, GICD_CTLR_RWP, …)`。
- `gic_init` 和 `secondary_main` 里重复的“写 WAKER 再等”都换成 `gic_rdist_wake`。这样两条启动路径用一个 host 用例就能测到。
- `secondary_main` 在唤醒之前先写 `percpu[id].cpu_id`（原来在上线时才写）。否则副核的 `BUG` 行在日志缓冲里会记成 pCPU 0。
- 循环每一轮**先读计数器，再读寄存器**，到期前的最后一眼一定是寄存器。所以 QEMU 宿主卡住几秒或几分钟，醒来后只要位已清零就正常返回。
- 到期打印一行，含寄存器名、地址、最后一次读到的值，然后 `cpu_arch_halt()`：
  `[hv] BUG: GIC: GICD_CTLR.RWP stuck (0x… reads 0x…), halting`

**为什么停机，不照 Linux 继续**：Linux、Xen、xvisor 都是 1 s 后打印并继续。这里 `gic_spi_disable` 返回就等于“这条线已经关了”：接着会改触发方式、改路由，或者把线交给别的 VM。没关成就继续，旧的一次中断可能送给新主人。RWP 是整个 distributor 的状态，不是这一条线坏了，所以也没有“只弃用这条线”的做法。

**停机的代价**：停机时仍握着 `pt_lock`（多半还有 `ptdev_lock`），别的 pCPU 一碰直通中断也会停在锁上。这与 `its_send` 相同，区别是控制台上有了原因。

**为什么是 10 s**：正常是微秒级。停机不可挽回，所以比 Linux 的 1 s 再宽 10 倍；代价只是坏硬件晚 9 s 报告。RK3588 上量过一次改路由写的全程（陷入、关、等 RWP、写路由、开），147 万次里最长 7.9 µs（[改路由报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)）；本片之后是 8.75 µs，仍差约一百万倍。

**计数器够早吗**：够。`cpu_arch_now` 和 `cpu_arch_timer_freq` 只读 `CNTPCT_EL0`、`CNTFRQ_EL0`，EL2 随时能读，不依赖 `vtimer_init` 或 percpu。计数由固件启动，`gic_init` 之后不久的 `pcie_link.c` 已经靠它延时。副核同理：`CNTFRQ_EL0` 每核一份，由固件设置。

**`CNTFRQ_EL0` 为 0 时**按 1 GHz 算。0 是合法的返回值：调度器遇到它只是不武装时间片，照常运行。不处理的话上限就是 0，好的 GIC 只读一次就被判死。计数器更慢时只会等得更久（24 MHz 时约 7 分钟）。计数器完全不走时，仍和以前一样一直转。

```mermaid
sequenceDiagram
    participant H as HC_PTDEV 释放（pCPU 0）
    participant G as gic_v3.c
    participant D as GICD
    participant P as pCPU 1
    H->>H: 拿 ptdev_lock、pt_lock
    H->>G: gic_spi_disable(线)
    G->>D: 写 ICENABLER
    loop 直到 RWP = 0，或已过 10 s
        G->>G: 先读计数器
        G->>D: 再读 GICD_CTLR
    end
    alt RWP 清零
        G-->>H: 返回：线已关，可以换主
    else 10 s 仍为 1
        G->>G: 打印 BUG，停机，锁不放
        P->>P: 下一次直通中断停在 ptdev_lock
        Note over H,P: 线没有换主；控制台上有原因
    end
```

**设计模式**：沿用 `its_send`、SMMU `sync` 的“有界等待，到期打印并停机”，不需要 GoF 模式。

**放弃的方案**：

| 方案 | 为什么不 |
|---|---|
| 打印后继续（Linux） | 见上：换主之前必须真的关掉 |
| 返回错误 | unbind 和改路由没有能处理它的调用方；一路改返回值，最后还是要停机 |
| 让整机停下或复位 | 现在没有停住别的 pCPU 的机制；GIC 坏了，kick 也不可靠 |
| 照 ITS 用循环次数 | 时间随 MMIO 快慢变，差两三个数量级 |
| ITS、SMMU、UART 也换用新函数，或放进 `cpu.h` | 没有缺陷要修，还要多过一轮硬件回归 |

## VENG1 关着时的时钟：复核结果，不在本片

- **属实**（读）。`A/irq/irq_handler.c:135-153`：PPI 27 到来而 guest 的 group 1 关着，就软件注入一次并屏蔽 PPI 27，之后只有 guest 写 `ISENABLER0` 或 vCPU 重新上线才解除。写 `ICC_IGRPEN1` 不陷入，所以“先使能 PPI 27，后开 group 1”的 guest 只收到一次时钟。`:152` 写标志还会盖掉别的 vCPU 同时写的使能。
- **不放进来的原因**：改法要推翻 ADR-0013 的一条决定，须先独立审查；host 测不到 `irq_handler.c`，要新的 QEMU 用例；它在每次时钟中断都走的路径上，不该和从不触发的诊断路径同一片回归。设计与结果见 [VENG1 关着时的时钟](2026-12-28-vtimer-group-off.md)。

## 范围

- 产品：`A/irq/gic_v3.c`、`A/irq/gic_v3.h`、`A/cpu/secondary.c`。
- 测试：新增 `tests/host/gic_v3_test.c`、`gic_v3_fake.h`，Makefile 接入 `host-test`。
- 不做：x86（ICR、AMD-Vi、VT-d 已有次数上限）、`common/`、hypercall ABI、提交到仓库的 QEMU 故障钩子、上面“接受”和“已够”的各项。

## 验收结果

host 用例编译产品的 `gic_v3.c`，GICD、GICR 是两块内存。驱动用 `-fsanitize=thread` 插桩但不链接 libtsan，每次访问寄存器之前都先进测试的回调，时间和状态位都在那里推进。所以没有信号、线程和真实的等待。

四个入口各跑 A1–A6：`gic_spi_disable`、`gic_spi_config`、`gic_init`、`gic_rdist_wake(1)`。

| # | 条件与期望 | develop | 修复后 |
|---|---|---|---|
| A1 | 位立刻清零，或 3 ms 后清零：返回，没有 `BUG` | PASS | PASS |
| A2 | 位在 5 s 后清零：一直等到清零才返回 | PASS | PASS |
| A3 | 位一直不清：20 s 之内打印 1 行 `BUG`（寄存器名、地址、值），停机 1 次 | **FAIL：没有上限** | PASS |
| A4 | 任意两次读之间停一小时：返回，没有 `BUG` | PASS | PASS |
| A5 | 等待结束之前没有写 `ICFGR`、`IROUTER`、`ISENABLER`，也没有写 redistributor 的 SGI/PPI 帧 | PASS | PASS |
| A6 | 唤醒只清这个 pCPU 的 ProcessorSleep，WAKER 的其他位和别的 pCPU 都不变 | `gic_init` PASS；`gic_rdist_wake` 不存在，FAIL | PASS |
| A6b | `CNTFRQ_EL0` 为 0：3 ms 后清零就返回；一直不清则同 A3 | 清零 PASS；**不清 FAIL：没有上限** | PASS |
| A7 | QEMU，一次性：RWP 的掩码换成恒为 1 的 ARE_NS，跑 `irqinj` | — | 第一次绑定时等 10000 ms，出现 `BUG` 行，用例失败 |
| A8 | QEMU，一次性：pCPU 1 的唤醒等一个恒为 1 的位 | — | 等 10000 ms，出现 `BUG` 行；pCPU 1 不上线，VM0 照常跑完 |

- develop 上共 385 项，19 项失败，全部是 A3、A6b 的“一直不清”和缺少的函数（`gate/red-base.txt`）。修复后 548 项 0 失败，连跑 50 次相同，`-O0`、`-O1`、`-Og`、`-O2`、`-O3`、`-Os` 都通过（`gate/opt.txt`）。
- **A8 的退出码不说明问题**：`irqinj` 不需要 pCPU 1，第一次跑不到 10 s 就全部通过，rc=0，日志里没有 `BUG`。要让 QEMU 多留十几秒，再到控制台日志里找 `BUG` 行（`gate/a8-console.log`）；那次 rc=2 只是 QEMU 被超时结束。
- A7、A8 的控制台显示的地址是 `GICD_CTLR`，因为借用了它的位。日志缓冲里的 pCPU 编号没有验证（读）。
- 反汇编：每一轮先调 `cpu_arch_now`，再 `ldr` 寄存器。

**会假通过或假失败的写法**：

- 位只在 `cpu_arch_now` 里清：develop 从不读计数器，A1、A2、A4 会**假红**。本片的草图就踩过。
- A3 只看“停机了”：上限为 0 或只读一次也会过，要和 A2 一起看。
- A4 只清位、不跳时间：读的先后写反也会过。
- `cpu_arch_halt` 的替身直接返回：没有停机的实现也看不出差别。
- 只跑 QEMU 门禁：QEMU 的 RWP 恒为 0，WAKER 立刻完成，**一次也不会真的等**。

## 变异

`gate/mut.txt`，在最终版本上跑，共 44 个：39 个被杀死（含频率为 0 的 5 个），1 个编译不过，4 个存活（下表前 3 行）。

| 没被杀死的（第 4–6 行由审查发现，`review.md`） | 为什么接受 |
|---|---|
| 上限改成 6 s 或 19 s | 用例只要求多于 5 s、少于 20 s，确切的值不重要 |
| `now < end` 改成 `now <= end` | 等价，至多多看一次 |
| 用非 volatile 读寄存器 | host 上插桩使每次读都发生；产品靠 `mmio_read32` 和评审 |
| `gic_init` 不写 `GICD_CTLR` | 不属于等待；漏写时 QEMU 门禁收不到中断（推断） |
| `gic_spi_config` 在 RWP 清零前写 `IPRIORITYR` | 用例只查触发方式、路由和使能 |
| 位清零后再多等 4 s | 只慢，不错 |
| `secondary.c` 不调 `gic_rdist_wake` | host 编译不了 `secondary_main`，靠 A8 和评审 |

## 审查

独立审查通过，没有阻塞项。3 个 minor：

1. `CNTFRQ_EL0` 为 0 时好的 GIC 被判死：**已修**。本 spec 原来写“那时调度器也已不能用”，是错的。
2. 副核的 `BUG` 行记成 pCPU 0：**已修**。
3. 用例放过的几种错误：**接受**，已列入上表。

另有 1 个 nit（`wait_clear` 有两个出口，ACRN C-CU-02）：接受，与 `its_send`、SMMU `sync` 一致。

审查还指出一个新的代价：GIC 若在 10 s 之后才恢复，以前这个 pCPU 会跟着恢复，现在已经停机。接受。

## 验证

- 构建：叠放的 5 个提交逐个构建，qemu_virt、RK3588、x86 SVM / VMX、DM 都是 0 警告，arch 边界检查 PASS，`make host-test` rc=0（`gate/builds.sum`）。
- D，快验：`make test` rc=0，1009 s（审查修正之前的 668c513a）；`test-qemu-irqinj` 在 797024ad 上 rc=0。
- **共用门禁（D）**：叠放头 e65831d4，本片在最底下，上面的提交没有改 `gic_v3.c` 和 `cpu/`。`make test` rc=0，1035 s；`make test-linux` 2 次 rc=0，424 s、420 s；长跑 rc=0，1801 s；host-test rc=0。x86 SVM / VMX、x86 Linux（SVM）、OP-TEE、HSM fuzz 也都 rc=0。A7、A8 在这个头上重跑，都等了 10000 ms，出现 `BUG` 行。
- **RK3588**：同一个头，1 次上电。
  - Linux：VM0、VM1 到 shell，VM2 反复启动；VM1 的 CPU1 下线、上线 12 轮，0 失败；直通网卡每轮都有发送和中断。**没有测接收**：对端不应答，ping 全部丢失，历次上板都这样。日志里没有 `[hv] BUG`。
  - `irqinj` 改路由压力，在真的 RWP 上反复走这个等待：发 4000 次，收 4000 次，改路由 1,437,632 次，没有误报。4000 次都落在 vCPU0，第二个核没有覆盖到。

改路由写的全程（24 MHz，VM1 量的）：

| | 最短 | 平均 | 最长 | 超过 10 µs |
|---|---|---|---|---|
| 2026-12-25，3 次 | 都是 14 tick，0.58 µs | 21.30–21.76 tick，0.89–0.91 µs | 189–196 tick，7.9–8.2 µs | 0 |
| 本次，1 次 | 21 tick，0.875 µs | 22.53 tick，0.94 µs | 210 tick，8.75 µs | 0 |

**不要紧，接受**：平均只多 0.03–0.05 µs（4%–6%），而且只在 guest 改路由、绑定和解绑时付，不是每次中断都付。最短多了 7 tick（约 0.3 µs），以前 3 次都是 14，不像是抖动；可能是每次等待多读一次 `CNTFRQ`、至少两次 `CNTPCT`（推断）；两次之间还合入了别的改动，没有单独量过本片，不能全算在它头上。最长一项只多 14–21 tick，本次只跑了一次，说明不了什么。

## 已知缺口与后续

1. `smmuv3.c:209`：`GBPA` 不应答时不打印就继续。之后若 SMMU 又没能打开，设备的 DMA 是旁路而不是中止。改成走 `stuck` 分支即可，下次改这个文件时做。
   2026-12-28 补：已修，写之前也等，见 [SMMUv3 的写入次序](2026-12-28-smmuv3-config-order.md)。
2. `gic_init` 写 `GICD_CTLR`（ARE、group 使能）之后不等 RWP，Linux 会等。这是缺一次等待，不是没有上限；固件一般已经打开 ARE（推断）。
3. 发布版不打印任何东西，停机仍是无声的，与别的 `BUG` 一样。
4. pCPU 停在唤醒上时，除 `BUG` 行外没有别的处理：它承载的 vCPU 不会运行，暂停也得不到确认（`vm_lifecycle.c` 已有 `shortcut:`）。
5. 停机路径在真机上没有走过，也没有办法让真的 GIC 卡住。
