# ARM：`vgic_flush` 一次算出 32 个私有中断的使能

- 状态：**已实现**，`2743958d`（产品，含第 5.2 节的夹具修正）和 `cee1c75b`（测试）；下文的 `db9ed9fd`、`44379912` 是叠到 develop 之前的同一补丁。评审 PASS，真机 L1–L5 全部达到（第 6.1 节）；关卡②通过，同批完整门禁也通过（第 6 节末表），合入 develop。日期 2026-12-30
- 基线：`7f942819`（feature/rt-cntp 的 head）
- 来源：[realtime-cntp-wake](2026-12-30-realtime-cntp-wake.md) 缺口 G6。`A/` = `hypervisor/arch/arm64/`
- 风险：R2（所有 VM 的中断投递都走这里）
- 证据：`hv-artifacts/rk3588-gates/vgicflush/arch/`（下文只写文件名）

证据等级：**B** = RK3588 上测到；**H** = 产品源码在 host 模型里跑过；**R** = 读源码或反汇编；**I** = 推断。

## 1. 值不值得做

**值得，因为改动极小（净增 5 行代码），不是因为收益大。** 它缩短延迟，普通负载的吞吐看不出变化。

### 1.1 谁调用，多常

| 调用处 | 何时 | 频率（R） |
|---|---|---|
| `irq_handler.c` kick 分支 | 别的 pCPU 给当前 vCPU 送 SGI、SPI、LPI | 每个 kick 一次 |
| `irq_handler.c` 维护中断 | LR 用完要补，或电平线要重采样 | 每个维护中断一次 |
| `vgic_restore` | 每次换入 | 时间片到期约 100 次/s，加每次被唤醒 |
| `vgic_block` | WFI 陷入后睡下 | 与换入成对：睡一次、醒一次共两次 flush |
| `vgic_spi_notify`、`vgic_sgi_trap` | 目标就是当前 vCPU | 每次投递一次 |
| `vgic_ppi_pend` | PMU 溢出、实时 VM 的 CNTP 到期 | 每次到期一次 |
| `vgic_deactivate` | guest 写 `ICC_DIR_EL1`（EOImode=1） | 每次一次 |
| `vgic_v3_mmio.c` 的 drain / refill / reprio，`vgic_pt_settle` | guest 改使能、组、优先级；解除直通 | 少见 |

PPI 27（CNTV）直写 LR0，**不经过** flush。普通的 VM 退出也不经过。

### 1.2 省多少

| 对象 | 今天 | 预计省 | 等级 |
|---|---|---|---|
| “算使能”一段 | A55 1165、A76 438 周期 | 几乎全部：每个 INTID 最多约 48 条指令、共 32 轮，换成一次约 20 条 | 今天 B，指令数 R，省多少 I |
| 实时 VM，一次 CNTP 或 PMU 中断，EL2 处理函数 | A55 2775、A76 1192 周期 | A55 约 1100（40%，0.86 µs），A76 约 400（34%，0.33 µs） | 今天 B，省多少 I |
| 普通 VM，一次 kick | A55 2.3–2.6 µs，A76 1.1–1.3 µs（`kickprio/green/board/run1.out`，base） | 同一段代码：A55 约 0.86 µs，A76 约 0.33 µs | 今天 B，省多少 I |
| 普通 VM 的 CPU 时间 | 没有真实负载下的 flush 频率 | 频率 × 0.86 µs：每秒 1000 次省 0.09%，10000 次省 0.9% | I |

- 今天的数来自 `rtcntp/green/board/run3.out`，10000 次的平均值，一次上电。各段的数含打点本身的时间。
- 实时 VM 还有一项间接收益：用 `TVAL` 从“现在”重装的系统，每次迟到都累积成时钟变慢（来源文档第 6.1 节），这部分按比例减少（I）。
- `run3.out` 里“扫待决集合 615”**不含 LPI**：那台 VM1 没有 vITS（R）。有 vITS 的 VM 还要多扫 128 个字，没有测过。

## 2. 事实（R）

`spi_enabled(v, i)` 对 `i < 32` 就是三个条件同时成立：`GICD_CTLR & 3` 不为 0，`isenabler0` 第 i 位为 1，`igroupr0` 第 i 位为 1。今天问 32 次，每次重读这三个字。

同一个判断的全部使用处：

| 处 | 用途 | 本片 |
|---|---|---|
| `vgic.c` 撤回循环 | LR1–LR3 里只待决的软件项还能不能投递 | 不动 |
| `vgic.c` 的 `en` 循环 | 取哪些 SGI 和手工置位的 PPI | **改这里** |
| `vgic.c` 的 `take()` | SPI、LPI，以及 `spi_pend[0]` 里直通的 PPI 23、30 | 不动 |
| `vgicv3_irq_enabled` | 上面三处的实现；产品里没有别的调用方，三个 host 测试也直接调用 | 私有部分改为调用新函数，结果不变 |

`vtimer.c` 和 `vgic_init` 单独读 `isenabler0`，问的是别的问题，不改。

## 3. 改动

`cand.diff`，只碰 `A/vgic/` 的三个文件：

```c
/* vgic_v3_mmio.c */
u32 vgicv3_priv_enabled(const struct vm *m, u32 vcpu)
{
    const struct vgicv3_redist *r = &m->arch.vgicr[vcpu];

    if ((__atomic_load_n(&m->arch.vgicd.ctlr, __ATOMIC_RELAXED) & 0x3U) == 0U)
        return 0U;
    return __atomic_load_n(&r->isenabler0, __ATOMIC_RELAXED) &
           __atomic_load_n(&r->igroupr0, __ATOMIC_RELAXED);
}

/* vgic.c，代替 32 次的循环，位置不变：在撤回和 dmb_ish 之后 */
u32 sgi = vgic_sgi_take(v, vgicv3_priv_enabled(v->owner, v->vcpu_idx));
```

实现与原型逐行相同，只把“can `intid` be delivered…”那段注释放回它说明的 `vgicv3_irq_enabled` 上面（原型把新函数插在了两者之间）。产品代码新增 19 行、删 14 行。

`vgicv3_irq_enabled` 的 `intid < 32` 分支改为取这个掩码的一位，参数检查保留在前。这样 `GICD_CTLR` 的规则只有一份，现有测试也顺带测到新函数。

**模式**：不需要。放弃的写法：在 `vgic.c` 里直接写表达式（少一个函数，但规则有两份）；把掩码缓存进 vCPU（多一个要保持一致的状态）。

### 3.1 为什么投递的东西不变

- **单线程**：对每个 i，掩码第 i 位等于旧判断，按定义成立。flush 的其余代码一行不改，所以结果相同。
- **有兄弟同时写**：旧代码把三个字各读至多 32 遍，中间可能变；新代码各读一遍，读的次序相同。“32 遍读到的都相同”本来就是旧代码允许的一种执行，所以新的结果都是旧的可能结果，没有新行为。反过来，少了“前几个 INTID 按旧值、后几个按新值”的混合。

### 3.2 掩码必须在屏障之后读

撤回循环和 `en` 读的是同样的字，看上去可以合并成开头读一次。**不可以**：

```mermaid
sequenceDiagram
    participant F as 本 pCPU，vgic_flush
    participant M as 待决集合与使能位
    participant S as 兄弟，写 ISENABLER0
    F->>M: 撤回循环读使能：关着
    F->>M: 把这一份放回待决集合
    F->>F: dmb ish
    S->>M: 写使能，dmb ish
    S->>M: 看待决集合：有就 kick
    F->>M: 算掩码，必须在这里读
    Note over F,S: 至少一方看见另一方。掩码若在撤回之前读，可能两边都没看见，中断就没人送
```

这是“同一操作里不把一个值读两遍”的有意例外：两次读回答两个问题，中间隔着屏障。每一次读的内部仍只读一遍。

### 3.3 必须保持的

| 项 | 怎样保持 |
|---|---|
| 优先级次序，同级先小 INTID | `vgic_want_keep` 和各循环的次序不动 |
| 组、`GICD_CTLR` | 新函数里；`CTLR` 的 bit 0 或 bit 1 都算开 |
| 撤回规则，只撤软件项 | 不动 |
| HW 链接的项，`spi_pend[0]` 里的 PPI 23、30 | 仍由 `take()` 判断，不进 `sgi_pending` |
| LPI | 不动；新函数只管 0–31 |
| 锁 | 新函数不拿锁，与旧的一样；`sgi_lock`、`spi_lock` 不嵌套；关着的位不离开集合 |

## 4. 门限（开工前定，之后不改）

在 RK3588 上量，单位是 CPU 周期（`PMCCNTR_EL0`）。`CNTPCT` 每步 292 ns，只作记录，不作判定。

**量法**：沿用 `rtcntp/green/board/` 的场景（VM1 实时，vCPU 在 pCPU3 = A55、pCPU4 = A76，每行 10000 次），**同一次上电**依次跑 base、final、split。base 是 rt-cntp 的最终 head，final 只多本片。

- 判定只用 base 和 final，两者的 flush 里都没有打点。split 只用来解释结果；`patch.py` 里定位 `vgic_sgi_take(v, en)` 的那一处要跟着改。
- “EL2 处理函数”= `el2_irq_handler` 从应答之前到 `irq_take` 返回之后，取平均。
- 新加一行 **SGI**：guest 用 `ICC_SGI1R_EL1` 给自己发 SGI，从写之前量到处理函数第一次读计数器，取平均。它走普通 VM 也走的 `vgic_sgi_trap` → flush。

| 号 | 量 | 今天 | A55 必须 | A76 必须 |
|---|---|---|---|---|
| **L1** | CNTP 行，EL2 处理函数平均，final 比 base 少 | 2775 / 1192 | **≥ 900** | **≥ 300** |
| **L2** | EL2 开始到 guest 处理函数，CNTP 中位减 CNTV 中位，final | 2385 / 900 | **≤ 1500** | **≤ 650** |
| **L3** | SGI 行平均，final 比 base 少 | 没有测过 | **≥ 900** | **≥ 300** |
| L4 | CNTV 行中位，final 对 base（不经过 flush，是对照） | 532 / 2086 | 变化 ≤ 5% | 变化 ≤ 5% |
| L5 | CNTP、CNTV 行 | 10000/10000 | 不丢、不多，最晚 ≤ 50 µs | 同左 |

- 900 和 300 约是“算使能”一段的四分之三，给打点误差和代码位置的变化留余量。
- base 的 CNTP 平均与 2775 / 1192 相差超过 5%，先查清原因再判。
- 最大值、p99、频率、split 各段只记录。
- **达不到就记为没有达到**，不换量法改判。L3 没有量成，也算没有达到。

## 5. 怎样证明新旧相同

纯提速没有会在 base 上失败的功能用例。base 上不达标的是第 4 节的 L1–L3；下面两例守的是“不变”。

| 号 | 用例 | base 上 |
|---|---|---|
| T1 | `vgic_mmio_test`：随机的 `CTLR`（bit 0、1 的四种组合都要出现）、使能、组、vCPU。**旧表达式逐字抄进测试**作标准，逐位比对新函数，也比对 `vgicv3_irq_enabled` | 编译不过，因为没有新函数 |
| T2 | `vgic_fuzz_test`：用 `-Wl,--wrap=vgic_sgi_take` 截住**每次** flush 传的掩码，与旧循环的结果比；要求掩码非 0 和分发器关着都出现过 | 通过 |

标准不能用今天的 `vgicv3_irq_enabled`：它会调用新函数，错会一起错。

原型已经这样比过（H，`oracle.py`、`mut-oracle.txt`）：默认种子 48432 次 flush 全部相同，其中 249 次分发器关着；另外三个种子各 100000 步，共约 17.8 万次，也全部相同。

### 5.1 变异，必须全部抓到

“今天的测试”是修好第 5.2 节的夹具之后的 `lifecycle_model`、`vgic_race`、`vm_vgic_race`、`vgic_fuzz`、`vgic_mmio`（H，`mut-tests-today.txt`）。“旧循环作标准”是 T2 的原型。

| 变异 | 今天的测试 | 旧循环作标准 | 应由谁抓 |
|---|---|---|---|
| `no-ctlr`：不看 `GICD_CTLR` | `lifecycle_model` | 抓到 | T1、T2 |
| `ctlr-1`：只认 bit 1 | **全部放过** | 抓到 | T1、T2 |
| `no-group`：不看组 | `lifecycle_model`、`vgic_race` | 抓到 | T1、T2 |
| `vcpu0`：总读 vCPU0 的帧 | `vgic_race` | 抓到 | T1、T2 |
| `early`：掩码在撤回之前读 | `vgic_race`（“enabled again as a flush took its disabled copy back”） | 放过，单线程看不见 | 现有的 `vgic_race`，不许删弱 |

GREEN 补跑一个：调用处传全 1，应由 T2 抓。

**实现之后重跑**（H，`green/mut.txt`，对 `44379912`）：六个全部被杀。

| 变异 | `vgic_mmio`（T1） | `vgic_fuzz`（T2） | `vgic_race` | `lifecycle_model` |
|---|---|---|---|---|
| `no-ctlr` | 杀 | 杀 | 过 | 杀 |
| `ctlr-1` | 杀 | 杀 | 过 | 过 |
| `no-group` | 杀 | 杀 | 杀 | 杀 |
| `vcpu0` | 杀 | 杀 | 杀 | 过 |
| 全 1 | 过（不经过调用处） | 杀 | 杀 | 杀 |
| `early` | 过 | 过 | 杀 | 过 |

### 5.2 夹具必须先修（H）

改完之后 `lifecycle_model_test` **每次都失败**三例，报“a pCPU waits for a lock nobody gives back”：`interrupt in a WFI`、`disabled interrupt in a WFI`、`MSI held, moved between vCPUs switched out`。**不是产品的错**：

- 这些用例让一个 pCPU 走 n 次原子访问就停住，再让别的 pCPU 做事。旧循环一次 flush 在模型里几乎总是 81 或 82 次访问（分发器开着、使能位关着的 INTID 不再读组），新代码 3 次，少约 78 次。前两例的 n < 100，以前大多停在循环里，没有走到拿锁的地方。
- 循环没了，同样的 n 停得更靠后，正好停在持锁的一步。前两例持有的是 vCPU 2.0 的 `spi_lock`（`life-frozen-in-lock.log` 打印出 HELD）；第三例 `case_msi_stale` 是 VM2 的 `irq_lock`，与 `spi_lock` 无关：pCPU2 停在 `ptdev.c` 持有它的一段里，pCPU3 在等它（评审用 gdb 看到）。两把锁都只在短的临界区里拿，EL2 关着中断，真机上持有者不会这样冻住。
- 2026-12-29 订正（评审 minor 1）：原文写“占 96 次访问”，并把第三例也算成 `spi_lock`，都不对。
- 所以这两例今天比它们的注释说的弱：“every step of a trapped WFI”其实只到 flush 中间。

修法是文件里已有的写法 `crossing = true`（“it may hold a lock”），共 5 行（`harness.diff`）。修好后 base 和原型都通过。它随产品提交一起进，否则那个提交单独过不了 host-test。

夹具修正有没有盖住别的错：把以前三片的变异和自造的漏锁变异在“旧夹具 + 旧代码、新夹具 + 旧代码、新夹具 + 新代码”三种组合下各跑一遍，比较哪些用例失败（H，`green/life.txt`、`green/life-again.txt`）：没有一个变异因夹具修正或新代码而少掉失败的用例，与 RED 对原型跑的结果逐行相同。`lifemodel` 的 `ppi pend kept` 套不上现在的代码，没有跑。

## 6. 门禁

1. 每个提交：`make host-test`、`check-arch-boundary`；qemu_virt、rk3588 和 x86 stub 构建，0 警告。
2. D：`make test`，`make test-linux`，`test-qemu-pmu` 10 次。
3. RK3588：第 4 节；另一次启动，两台 Linux VM 到 shell。与同批切片共用一次上电。
4. x86 真机和 DM 门禁不适用：不改 x86、DM 和通用层。

**已跑**（日志在 `green/`）

日志里写的是 `cb8bfcce` 和 `4ce22f0c`：评审后只改了产品提交的消息，两个提交的 tree 与 `db9ed9fd`、`44379912` 完全相同。

| 项 | 结果 |
|---|---|
| 两个提交各自：全部构建、`host-test`、`check-arch-boundary`、`check-atomics` | rc=0，0 警告，`host-test` 119 个 PASS（`builds.sum`） |
| 旧循环作标准，对最终代码 | 四次运行共约 75.5 万次 flush，全部相同（默认种子 48432 次，种子 11、12、13 各 100000 步；其中分发器关着的共 4464 次）（`mut.txt`） |
| 模型、模糊、竞争测试各 10 次 | `lifecycle_model`、`vgic_fuzz`、`vgic_mmio`、`vgic_race`、`vm_vgic_race`、`vcpu_state_race`、`irq_shut_race` 都是 10/10；`vgic_fuzz` 另换 10 个种子，10/10（`rep.txt`） |
| D：`test-qemu-pmu` 两次，`test-qemu-kick` 一次 | rc=0（`gate.sum`） |
| 板上镜像的 QEMU 版（base、final、split） | 三个都跑到 `[ct] done`，CNTV、CNTP、SGI 各行 200/200，不丢、不多；PPI 30 关着的对照行照预期睡过 3 次（`gate-ct-*.log`） |
| `make test`、`make test-linux`、`test-qemu-pmu` 10 次 | 同批门禁（`1bfe980a`）：`make test` 1 次、`make test-linux` 3 次、PMU 5 次（另有实现者的 2 次），kick 10 次、msi-storm 5 次、psci / vtimer / wfi / preempt / xvm / lifecycle 各 3 次、长跑 1801 s、OP-TEE，全部一次通过；RK3588 回归通过。计划的 PMU 10 次只跑了 7 次 |
| RK3588，第 4 节的 L1–L5 | 全部达到，一次上电，见第 6.1 节 |
| RK3588，两台 Linux VM 到 shell | 到，同一次上电 |
| 评审（`review.md`，独立只读） | PASS，无 blocking、major；4 个 minor、1 个 nit，裁定见第 6.2 节 |

QEMU 上的周期数不是真机的周期，只用来确认镜像跑得完，不与门限比较。

### 6.1 真机结果（B，RK3588，2026-12-29，一次上电）

日志 `green/board-run/run1.out`、`board-1.log`，判定 `rejudge.out`。每行 10000 次。

| 号 | A55 | A76 | 判定 |
|---|---|---|---|
| L1，EL2 处理函数平均 | 2755.9 → 1597.3，少 1158.6（≥ 900） | 1210.3 → 785.5，少 424.8（≥ 300） | 达到 |
| L2，CNTP 中位减 CNTV 中位 | 1211（≤ 1500） | 453（≤ 650） | 达到 |
| L3，SGI 平均 | 2961.0 → 1821.0，少 1140.0（≥ 900） | 3166.4 → 2509.4，少 657.0（≥ 300） | 达到 |
| L4，CNTV 中位 | 528 → 528 | 2176 → 2176 | 达到 |
| L5，不丢、不多，最晚 ≤ 50 µs | 10000/10000，最晚 2458 ns | 10000/10000，最晚 5375 ns | 达到 |

- base 的 CNTP 平均与定门限时的 2775 / 1192 相差 0.7% 和 1.5%，在 5% 之内；base 与 final 的主频相差不到 0.1%。
- L3 不是离群值凑出来的：中位也少了 1134 和 651，base 的最大值只有 3759 和 3484。
- split：“算使能”一段 A55 1165 → 31，A76 438 → 7；其他各段相差不超过 5 个周期。
- A76 的 SGI 少了 657，比这一段的 438 还多，原因没有查。结论只用“至少 300”。
- **判定程序的先后。** 门限早于代码。按评审意见加严的 `read.py` 是在 base 已经开跑之后保存的（base 18:40:04 开始，`read.py` 18:40:54，final 18:41:10 开始），所以不能说“早于第一个结果”；那时 final 还没有任何数，实现者说没有打开过日志。上板时带的旧版 `read.py` 判定相同（`run1.out`）。

**一个没有解释的离群值。** final 的 A76 CNTV 行有一个样本是 6711 周期（按计数器 5375 ns），其余最大约 2400。rt-cntp 第 3 次测量也有一个：7233 周期，同一行，也在它的 final 镜像里。

- 不是本片引入的（R、B）：rt-cntp 的 final 就是**本片的 base**，产品代码只差 `IGROUPR0` 写路径上的 3 行，而本片的 base 没有出现。同样的代码一次有、一次没有。CNTV 直写 LR0，不走 flush；这条路上的 `el2_irq_handler`、`gic_ack_irq`、`vgic_prio`、`vgic_inject_hw`、`sched_wake` 在三个镜像里指令相同（比较时略去地址和立即数）。
- 两次都在“final”里，不足以说明与镜像有关：两次上电的次序都是 base、final、split，镜像和次序分不开，而且一共只有两个样本。
- 多出的时间在 EL2 开始计数之后：多约 4500 周期（3.6 µs），与计数器多出的 3.8 µs 相符，所以不是中断到得晚。是在处理函数里、返回路上还是 guest 里，日志没有记，**原因未知**。
- 不挡合入：离 50 µs 还有 9 倍，L5 达到。记为缺口 G3，连同查清的办法。

### 6.2 评审意见的裁定

| # | 裁定 |
|---|---|
| minor 1：提交消息和第 5.2 节的原因写错 | 接受，都已改；改消息没有改 tree |
| minor 2、3、4：`read.py` 静默取最后一份日志、不判主频、HOLD 时末行误导 | 接受，已加严；对同一份日志重判，结论不变 |
| nit 5：`VGICFUZZ_STEPS=2000` 覆盖不足会失败 | 接受现状，不改：默认步数不受影响，失败是说覆盖不够，正是断言的用意 |

**关卡②裁定**（2026-12-29）：对 base `7f942819`、head `44379912`（产品 `db9ed9fd`）**有条件通过**，条件是同批完整门禁在最终 head 上全部通过。develop 现在的 `e4216479` 只多文档。改动没有超出第 7 节，产品新增 19 行，上限 20。

## 7. 预算与范围锁

| 项 | 上限 | 原型 |
|---|---|---|
| 产品代码，新增行（含注释） | 20 | 17，另删 12 |
| 夹具修正 | 8 行 | 5 |
| T1、T2 | 60 行 | — |
| 时间盒 | RED 与 GREEN 合计半天；板上 1 小时、最多 2 次上电 | — |

提交：产品 1 个（含夹具修正），测试 1 个，文档 1 个。

**不做**，触发条件是有 guest 给出具体的延迟要求，而本片之后仍不够：

- 取 SGI 的 32 轮循环改成只走置位的位。很便宜，但省多少没有测过，而且会让本次测量混进第二个原因。
- 待决集合加“哪些字非空”的摘要。要多一份与集合保持一致的状态，锁规则也要重写。
- 有 vITS 的 VM 每次扫 128 个 LPI 字：先测再说，记为缺口 G1。
- 应答（283 周期）、放置（386 周期）、LR 读写。
- 把 CNTP 改成像 PPI 27 那样直写 LR0。

## 8. 停止条件

1. rt-cntp 没有合入，或最终 head 改了 `vgic_flush`、`spi_enabled`、`vgicv3_irq_enabled` 的语义：重读第 2、3 节再开工。
2. 产品新增超过 20 行，或发现要改锁、改 `take()`、加状态：停下报告。
3. T1 或 T2 出现一次不一致，或 `vgic_race` 失败：先解释，不许放宽标准。除第 5.2 节的三例外，不许为了通过再改别的用例。
4. L1 或 L3 不达标：不追加第 7 节的其他优化，报告后由主会话裁定合入还是放弃。改动本身无害，但它唯一的理由就是省时间。
5. L4 或 L5 不达标：不合入。
6. 时间盒到期：没做完的记为已知缺口。

## 9. 已知缺口

- G1 有 vITS 的 VM（post-launched 的 VM，或有直通 PCI 功能的 VM）每次 flush 在 `spi_lock` 里多扫 128 个字，真机上没有测过。
- G2 真实负载下每秒多少次 flush 没有数据，所以普通 VM 的总收益只能推断。
- G3 A76 上 CNTV 的单个离群值（第 6.1 节），原因未知。便宜的查法，只改板上场景，不改产品，搭下一次上电：每行多记最大样本的序号和它在 EL2 处理函数里的周期；次序改成 base、final、base、final。读法：
  - 总是第 0 个样本：是冷缓存，关闭；
  - 在 base 里也出现：与镜像无关；
  - 多出的周期在处理函数里：查这条路；不在：查返回路和 guest；
  - 四次都没有：仍记为未知，不再追，除非出现接近 50 µs 的样本。

## 10. 合入时要改的文档

- [realtime-cntp-wake](2026-12-30-realtime-cntp-wake.md) 的 G6：指向本文和真机结果。那一片“≤ 2 µs 没有达到”的记录不改判。
- `docs/reference/arm/vgic-injection.md`：flush 的步骤里写明掩码在撤回的屏障之后读。
