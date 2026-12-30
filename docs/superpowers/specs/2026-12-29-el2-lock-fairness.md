# EL2 自旋锁取票不公平：LDXR/STXR 可以一直失败

状态：完成，关卡②通过（见“合入记录”）。修复 `00724434`，测试 `faa1b559`，基于 `e350ddec`。测量的基线是 `c449c7a7`。证据在 `hv-artifacts/rk3588-gates/fairlock/arch/`（下文不写目录的文件都在这里）、`red/` 和 `green/`。诊断代码（`diag1.patch`、`diag2.patch`）不提交。

证据等级：**实测**＝板上日志；**读码**＝从源码得出，没有跑；**推断**＝由前两者推出。

## 结论

1. **原因成立（实测）。** 票据锁取到票以后才先来先得，取票本身是 LDXR/STXR 重试循环，没有公平性。两个 A55，一个紧循环取放同一把锁，另一个 300 ms（测试的上限）取不到一张票。只把取票换成 LDADD，同样条件最坏 0.2 us。
2. **客户机靠陷入打不出来（实测）。** 约 6.9 亿次取锁，最坏 10.5 us，没有一次超过 100 us。所以按“客户机现在能利用”这个标准，**它不是产品缺陷**。
3. **develop 里有一处 EL2 自己的轮询，形状相同：`restart_poll`。它没有饿死别人（实测，R4）**：193 万次取锁，最坏 0.5 us。目前没有已知的产品触发路径。
4. **裁定**：做，但只做 4 行的加固，不做新锁。理由是失败时没有上界：以后任何一处 EL2 紧轮询都可能碰上，代价只有 4 行。

## 测量

RK3588，pCPU0–3 为 A55 r2p0，pCPU4–7 为 A76 r4p0，都有 LSE（`ID_AA64ISAR0_EL1.Atomic=2`）。计时器 24 MHz，分辨率约 42 ns。断电两次，两次之后都恢复了正常启动（`RESTORED-SAME`）。日志 `board/run1.log`、`board/run2.log`。

### 一个核等，别的核紧循环

等的核每 20 us 取一次；打的核在每圈里加 0–63 步延时，循环体有三种，共 192 格。表中是取票的最坏时间。

| 打的核 → 等的核 | LDXR/STXR | 超过 100 us 的格 | LDADD |
|---|---|---|---|
| A55 ×1（1）→ A55（2） | **≥ 300 ms，被测试截断** | 190 / 192 | 0.2 us |
| A76 ×1（5）→ A76（4） | **270.9 ms** | 189 / 192 | 0.2 us |
| A55 ×2（1、3）→ A55（2） | 7.2 us | 0 | 0.5 us |
| A55 ×3（0、1、3）→ A55（2） | 5.8 us | 0 | 1.1 us |
| A55 + A76（1、5）→ A55（2） | 11.0 us | 0 | 0.5 us |
| A76 ×2（4、5）→ A76（6） | 13.4 us | 0 | 0.2 us |
| A76 ×2（4、5）→ A55（2） | 9.3 us | 0 | 0.2 us |
| A55 ×2（1、3）→ A76（6） | 7.5 us | 0 | 0.2 us |

- 饿死的格里，打的核一圈 50–132 ns。更慢的单核循环没有测。
- **核多反而不饿死。** 两个以上的打者互相打断节奏（推断）。饿死取决于节奏和核的位置，不取决于竞争有多激烈。

### 所有核用同一个循环

每格 600 ms，表 `run1-matrix.txt`。

| 变体 | 紧循环最坏取票 | 隔 1–3 us 最坏取票 |
|---|---|---|
| LDXR/STXR（现状） | 85 us（2×A76）；数失败次数的那个变体 1497 us，连续失败 10945 次 | 1.7 us |
| 前面加 PRFM PSTL1STRM | 515 us（2×A76） | 2.9 us |
| `owner`、`next` 分在两行 | 6.1 us | 0.8 us |
| LDADD | 1.4 us | 1.1 us |
| LDADD，两行 | 0.5 us | 0.5 us |

取到票以后的等待都不超过 2.6 us。连续失败 10945 次直接说明时间花在 STXR 上。PRFM 没有用。分两行有帮助，但重试循环还在，没有保证。

无竞争时取放一次：A55 从 22 ns 变 26 ns，A76 都是 21 ns。

### 内存属性

锁所在页是 Normal WB、Inner Shareable（`S1_NORMAL`）。把锁放到 Normal NC 页，LDXR 直接异常：A55 `ESR=0x96000035`（DFSC 0x35，不支持的独占或原子访问），A76 `0x96000410`（同步外部中止）。NC 页上的 LDADD 没有测到，因为两个核都已停住。QEMU 在 NC 页上两种都不报错，所以 QEMU 查不出这类错误。

## 谁能碰到

### 客户机

真实 EL1 桩代码循环陷入，2 到 6 个 vCPU，覆盖 A55、A76 和混合。VM0 与 VM1 同时打全局的 `sgi_lock`（写 `ICC_SGI1R_EL1`，每次陷入约 1.6–3 us）；同一 VM 的 vCPU 打 `vgic_lock`（读 `GICD_CTLR`，约 0.6–1.2 us）。

| 运行 | 取锁次数 | LDXR/STXR 最坏 | 超过 10 us | LDADD 最坏 |
|---|---|---|---|---|
| run1，固定节奏 | 3.2 亿 | 10.5 us（4×A55 + 2×A76） | 1 次 | 2.0 us |
| run2，EL1 内加 0–63 步延时，最坏的一格再跑 10 s | 3.7 亿 | 1.1 us | 0 | 0.8 us |

客户机两次陷入之间至少隔着一次进出 EL2，到不了 50–132 ns 的节奏。

可以从 EL1 打、而且屏蔽 IRQ 时取的锁（读码）：

- **跨 VM**：~~`sgi_lock`（最便宜）~~（2026-12-29 去掉，见 [SGI 的锁](2026-12-30-sgi-lock-per-vcpu.md)）、直通 SPI 的 `pt_lock`、`pt_mmio.c` 的 `pt_lock`、`s2_op_lock`、`vdev_lock`、`ptdev_lock`、`iommu_lock`、物理 ITS 的 `its_lock`、`calls_lock`、`print_lock`，以及每个 pCPU 的 `q_lock` 和 `hv_timer` 锁。
- **VM 内**：`vgic_lock`、`its.lock`、`virq.lock`、`irq_lock`、`lc_lock`、vuart 和 vwdt 的锁、`spi_lock`。

只测了 `sgi_lock` 和 `vgic_lock`。其余的每次陷入做的事更多，节奏更慢（推断）。

### EL2 自己的轮询：`restart_poll`

静态 VM 复位时，它的 vCPU0 所在 pCPU 不睡，反复调 `vm_restart`：取 `lc_lock`，发现还有 pCPU 没确认暂停，放锁，再来一圈。同一时刻另一个 pCPU 可能在 Service VM 的 hypercall 里取这个 VM 的 `lc_lock`，IRQ 屏蔽。如果它正是还没确认的那个 pCPU，就成了环：

```mermaid
sequenceDiagram
    participant A as pCPU A（restart_poll）
    participant L as VM1 lc_lock
    participant B as pCPU B（VM0 的 hypercall，也承载 VM1 的 vCPU）
    A->>L: 取票，得锁
    A->>A: B 还没有确认：EBUSY
    A->>L: 放锁
    B-->>L: STXR 失败，重试（IRQ 屏蔽）
    A->>L: 再取票
    Note over A,B: B 取到票、放锁、退回调度循环后才能确认；A 要等 B 确认才停
```

一个打者对一个等者，正是最坏的形状。但 A 每圈还走一遍调度循环并取自己的 `q_lock`：实测每 527 ns 取一次 `lc_lock`（改后 560 ns），比饿死的节奏（50–132 ns）慢。B 取了 193 万次，最坏 0.5 us，没有一次超过 1 us，改前改后都是（R4，`red/board/run1.log`）。所以这个环没有成。

## 对 vITS 那次测量意味着什么

`lpimodel/board3` 的 30–747 ms 在尚未合入的分支上测得：一个 vCPU 干活，兄弟 vCPU 用“取锁、看 `busy`、放锁”轮询。develop 里没有这处轮询。

- **方向一致（推断）**：同类的核、同一个取票循环，量级也相同。
- **没有直接证明**：本次用同一份 ITS 诊断想靠切换取票方式来证明，但 LDXR/STXR 也没有失败，三 vCPU 最坏屏蔽 665 us。区别是核的位置：当时干活的在 pCPU0，兄弟在 2、3；这次干活的在 pCPU2，兄弟在 1、3。上面的扫描里 1、3 → 2 同样不饿死。
- 没有饿死时 LDADD 也更好：移动 MSI 的 MAPC 那一项，屏蔽时间从 490–665 us 降到 360–362 us（`run2-its.txt`）。
- **没有重测**，做不做由用户决定，本片的裁定不依赖它。没有重测之前，30–747 ms 既不能当作 ITS 模型本身的开销，也不能算作已被本片解决。要测就用原来的位置（pCPU0 对 2、3）。

## 设计

只在构建时选指令，两处：

1. `include/arch/spinlock.h`：`atomic_arch_fetch_inc_u32` 改成 `return __atomic_fetch_add(p, 1U, __ATOMIC_RELAXED);`，与 x86 同一写法，并改注释。
2. `board/rk3588/board.mk`：`board-cflags` 加 `-march=armv8-a+lse`。

`-mno-outline-atomics` 已经在 `arch-cflags` 里，所以 GCC 内联指令，不调 libgcc。没有 LSE 的板（`qemu_virt`，cortex-a72）仍是 LL/SC。

rk3588 映像的独占指令从 366 条到 0，LSE 指令从 0 到 183；`qemu_virt` 有 368 条独占指令，没有 LSE（`check-atomics`）。

内存序不变：取票仍是 relaxed（`LDXR`/`STXR` 变成不带后缀的 `LDADD`），进入临界区靠 `owner` 的 acquire 读（`LDAR`），解锁是 `STLR`。原来的汇编带 `memory` clobber，是编译器屏障；去掉后编译器可以把锁前的普通访问移进临界区，硬件本来就允许，所以没有代码能依赖它。

`board-cflags` 同时进 `CFLAGS` 和 `ASFLAGS`：EL2 的每个 C 文件都带 `+lse`，汇编文件也带，但 `.S` 里没有任何原子指令，这个标志对它们只是允许。`-march=armv8-a` 是 GCC 的默认值，其余代码生成不变。裸机测试 guest 用自己的 `SVM_CFLAGS`，不带这个标志；客户机 DTB 只取 `-D`。

### GoF 对照

- **采用 Strategy，构建时绑定**：接口是现有的 `atomic_arch_fetch_inc_u32`，由 `board.mk` 选实现，与 `CONFIG_NR_CPUS` 等板级选择同一处。不新增接口。
- **放弃运行时 Strategy**（函数指针或静态开关）：取票是最热的路径，而且盖不住下面那些编译器内建。

### 不选的做法

| 做法 | 为什么不选 |
|---|---|
| 启动时改写指令 | EL2 text 是只读可执行，仓库没有改写机制；为一块固定的 SoC 不值 |
| 运行时读 ID 寄存器再分支 | 量过：A55 从 26 到 30 ns；只修锁，其余 RMW 还是 LL/SC |
| PRFM | 实测没有用 |
| 分两行 | 实测有帮助，没有保证 |
| MCS 等别的锁 | 入队也要一次 RMW，同样的弱点 |
| 退避、WFE | 要调参数，仍然没有上界 |
| 只改 `restart_poll` | 下一处轮询还会遇到 |

### 一并修好的其他 RMW（读码）

这些内建今天在 arm64 上都是 LL/SC 循环，`-march` 之后全部变成 LSE：

- `sched.c` 抢占标志的 exchange；`vcpu_state.c:8` 的 exchange、`:54` 的 CAS；`vm.h:168` 计数、`:229`/`:241` `pause_state` 的 CAS；
- `vm_lifecycle.c:518` 和 `vpsci.c:47` `on_claim` 的 CAS，`vm_lifecycle.c:573` lifeline 的 CAS；
- `sbuf.c:78` 的 exchange、`:182` 的自旋 exchange，以及丢弃和登记计数；`ptdev.c:140` 的 `pt_gen`；`pci_vdev.c:322`/`:337`；
- `vgic_lr_place.c:329`、`vgic_v3_mmio.c:506`、`vgic.c:359`/`:373`/`:968`/`:1025`、`guest/vm.c:613`。

LSE 只让**单条** RMW 不再重试。`on_claim` 和 `sbuf` 那两处“抢不到就再来”的循环仍然没有排队，本片不改。

### 内存与 QEMU

- 架构只保证 Normal、Inner 和 Outer WB、可共享内存上的原子指令；别的属性可以报异常。EL2 的锁和上面的变量都在 WB 映像或 WB 内存里。ITS 和 SMMU 的 NC 表上没有原子操作（读码）。
- 开 MMU 之前没有正常路径上的原子指令（反汇编，`green/premmu.py`，从 `_start` 和 `secondary_entry` 沿每条分支和调用走到写 `SCTLR_EL2.M`）：从核一条都没有；主核只有 `printk` 的锁和计数，而且只在 `el2_mmu_bug`（页表配置写错时的 BUG 路径）里。那条路径改前多半也打印不出来（**推断**）：实测的只有 NC 页上的 LDXR，A55、A76 都异常；MMU 关闭时数据是 Device-nGnRnE，那里的 LDXR 没有测过，架构上是 IMPLEMENTATION DEFINED。LDADD 在两种内存上都没有测。
- QEMU 的 cortex-a72 没有 LSE，cortex-a76 有。TCG 不模拟独占监视器的争抢，两种都没有出现毫秒级饿死，NC 页上也不报错。

### 勘误

A55 读的是 Arm 的 SDEN-859338 v16.0 原文。A76 的 SDEN-885749 取不到，编号与版本取自 TF-A 的 `cortex_a76.S`，条件取自 Cortex-X1C 的 SDEN-1707914 里同名的 1827440、1951501，**假定**两者条件相同（推断）。

| 勘误 | 本板 | 影响 | 结论 |
|---|---|---|---|
| A55 867534，原子指令误更新 Stage-2 dirty 位 | r1p0 已修 | 要 EL1 且开 HA/HD | 不受影响 |
| A55 1221012，原子指令之后的 LDXR | r2p0 已修 | — | 不受影响 |
| A55 2109978，原子 store 可能不报 External abort | r2p0 受影响，C 类 | 只在内存已出错时 | 不用处理 |
| A76 1791580，**原子 store**（`ST<op>`）作为 far atomic 执行时破坏一致性 | r4p0 受影响，B 类 | 规避是固件置 `CPUACTLR2_EL1[2]` | 映像里没有 `ST<op>`，也没有目的为 WZR 的 `LD<op>`，条件不成立；`check-atomics` 拒绝 `ST<op>` |
| A76 1946160，**只带 acquire** 的原子指令可能越过较早的 release store | r4p0 受影响，B 类 | 要求较早的那条是写非 WB 内存的 release，或 far 的原子 store | 映像里有 8 条（`LDCLRA`、`SWPA`、`CASA`），没有原子 store；但 `s2_set` 用 `STLR` 写 SMMU 的 NC 表，**条件可以成立**。无害（读码）：那些表只有 SMMU 读，这 8 条同步的是 `busy`、`on_claim`、`lr_clr` 之类的 WB 变量，没有谁靠它们判断表是否写好；要 SMMU 看到时另有 `DSB ST` 和 `CMD_SYNC` |

- **固件多半没有打后两条的补丁（推断）**：SDK 里的 BL31 v1.47 反汇编，A76 的复位代码不碰这两处寄存器。板上是 v1.51，没有查。
- CI 的编译器（Ubuntu 24.04 的 `aarch64-linux-gnu-gcc` 13.3）生成的原子指令与本机工具链逐条数相同，`check-atomics` 通过。
- GCC 13.3 对结果不用的 `__atomic_fetch_*` 仍生成 `LD<op>` 加一个临时寄存器。换编译器后若出现 `ST<op>`，`check-atomics` 会失败，那时要重新看 1791580。

## 范围锁

**改**：`arch/arm64/include/arch/spinlock.h`、`board/rk3588/board.mk`、`arch/arm64/Makefile` 的一句注释、一个检查脚本与它的 Makefile 目标、`docs/reference/arm/atomics-and-cas.md`（其中“刻意不用 LSE”和“EL2 里没有 CAS”已经不对）。

**不改**：`spinlock.h` 的锁算法与布局、x86、`qemu_virt`、`restart_poll`、`vgic*.c`、`irq_handler.c`、`gic_v3.*`、`secondary.c`、`vmexit.c`。新发现的问题记到“已知缺口”。

## RED 用例

| 编号 | 用例 | 今天 | 之后 | 在哪里跑 |
|---|---|---|---|---|
| R1 | 反汇编 rk3588 映像，不得有 `ldxr`/`ldaxr`/`stxr`/`stlxr`/`ldxp`/`stxp` 一族，也不得有 `ST<op>` | 失败（366 条） | 通过 | 本机，确定性 |
| R2 | 同一脚本查 `qemu_virt` 映像：必须有独占指令，不得有 LSE 指令 | 通过 | 通过 | 本机；也证明 R1 的匹配式不是空的 |
| R3 | 一个核紧循环、一个核等（pCPU1 → 2、5 → 4、0 → 1），用产品的 `spin_lock` | 失败（≥ 300 ms，被截断） | 通过，最坏 0.5 us，28.8 万次没有一次超过 10 us | **只有板上** |
| R4 | `restart_poll` 与 hypercall 相撞：扣住 B 的确认，量 B 取 `lc_lock` 的时间 | 通过，最坏 0.5 us | 通过，最坏 0.5 us | **只有板上** |

- 饿死本身在本机和 QEMU 上都造不出来。R1 查的是“用了哪种指令”，不是“公平”，不能替代 R3。
- R3、R4 是不提交的诊断，可从 `diag2.patch` 的扫描改。
- R4 改前就通过，所以本片是加固，没有已知的产品触发路径。
- “之后”一列先由 RED 用 `cand.patch` 的映像测得（产品代码与提交的只差注释），又在叠片头 `69d80e4b` 上重测，结果相同。
- `host-test` 另加 `spinlock_test`（互斥、按票号服务、票号回绕）和检查脚本自己的测试。

## 变异

| 变异 | 谁抓 |
|---|---|
| 去掉 `-march=armv8-a+lse` | R1、R3 |
| 把 LDXR/STXR 汇编放回 `spinlock.h` | R1、R3 |
| 去掉 `-mno-outline-atomics` | 链接失败（`__aarch64_ldadd4_relax`） |
| 把 `+lse` 放到 `arch-cflags`（所有板） | R2；QEMU cortex-a72 第一次取锁就 UNDEF |
| 匹配式写错，永远匹配不到 | R2 |
| 映像里混进一条内联 `ldxr`，或 `.S` 里一条 `stlxrb` | R1 |
| rk3588 映像里混进一条 `stadd` | R1 的同一脚本 |
| 票号不递增、`owner` 加 2、不等待 | `spinlock_test` |

## 门禁

`make test`（含新的静态检查）、`make host-test`、`make test-linux`、x86 门禁照常，QEMU 都在 D 上。RK3588：R3、R4，加两台 Linux VM 到 shell，与基线比较启动日志。

## 已知缺口

- `lpimodel/board3` 的失败没有复现，因果是推断。本片不依赖它。重测没有跑，等用户决定；映像和驱动留在 `green/f5/`。
- 没有 LSE 的核运行 rk3588 映像，会在第一次取锁时 UNDEF，没有启动检查。SoC 固定，不加。
- A76 的勘误原文没有读到，板上 BL31 v1.51 是否置了 `CPUACTLR2_EL1[2]` 没有查（见“勘误”）。
- 将来的无 LSE 板（例如 A53、A72）仍有原来的弱点。接入那种板时重新设计。
- 第二次的诊断映像没有先在 QEMU 上跑完：D 的两个槽都被占用，先上了板。板上完整跑到了结尾并恢复。
- NC 页上的 LDADD 没有测。

## 时间盒

一个工作轮：RED、实现、一次上板（断电最多 2 次）、审查，到 2026-12-30 为止。到期没做完，只合入 4 行改动与 R1、R2；R3、R4 没跑的写进缺口，不顺延。R3、R4 在 12-29 跑完，用了一次断电。

## 合入记录

审查：通过，4 条 minor；三条已改（拒绝 `ST<op>`、标明推断、更新行号），一条是 `CLAUDE.md` 的检查项数，不在本片。

门禁与上板都在叠片头 `69d80e4b` 上跑，它含本片和后一片的 4 个 vGIC 提交；本片没有单独上板。证据在 `hv-artifacts/rk3588-gates/stack17/`。

- **门禁**：D 上 23 项第一次全部 rc 0，含 `make test`、`test-linux` 三次、`test-soak`、x86 SVM 与 VMX、OP-TEE 两项。`check-atomics`：rk3588 0 条独占、188 条 LSE；`qemu_virt` 378 条独占、0 条 LSE。11 个变异全部抓到，还原后通过（`gate/mut-fair/muts.sum`）。
- **RK3588**：断电两次，之后恢复正常启动（`RESTORED-SAME`）。带 LSE 原子指令的映像首次启动 Linux，整套场景 rc 0。R3 最坏 0.5 us，28.8 万次没有一次超过 10 us；R4 193 万次最坏 0.5 us。

**关卡②裁定：通过，可以合入。** 按加固合入，没有已知的产品触发路径。留下的风险是 A76 两条勘误的原文没有读到，见“已知缺口”。

## 参考

- Linux 上的同一问题（无 LSE 的 Cortex-A53，约 3 ms）：<https://lkml.iu.edu/hypermail/linux/kernel/2303.3/00226.html>，后续讨论 <https://lists.infradead.org/pipermail/linux-arm-kernel/2023-April/830268.html>
- Arm 的 LSE 介绍：<https://learn.arm.com/learning-paths/servers-and-cloud-computing/lse/intro/>
- [Cortex-A55 SDEN-859338](https://documentation-service.arm.com/static/6980d2059135fd4e42bc0dba)、[Cortex-X1C SDEN-1707914](https://documentation-service.arm.com/static/6a74a71351480a56b87b9cfd)、[TF-A 的 A76 1791580](https://android-kvm.googlesource.com/trusted-firmware-a/+/d7b08e69044611c13f2691011a0dc02383106474)
- ARM ARM DDI0487：独占监视器、原子指令与内存类型。章节号没有重新核对。
- 仓库内：[ARM64 CAS 与独占访问同步](../../reference/arm/atomics-and-cas.md)
