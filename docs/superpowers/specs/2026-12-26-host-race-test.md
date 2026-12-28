# host 测试里的真并发：ThreadSanitizer

- 状态：完成
- Jira：HV-8（追踪与安全）

## 问题

vGIC、hypercall、Stage-2 的 host 随机测试都是单线程，用随机交错代替并发。
跨 CPU 的竞态（漏锁、少屏障、先查后改）只能靠读代码发现；最近两片各有一处就是评审读出来的
（[vGIC 随机测试](2026-12-26-vgic-fuzz.md)的 M1 和缺口 4）。

## 方案

1. 每个 pCPU 一个 pthread，`this_pcpu` / 当前 vCPU 按线程区分；编译真实源文件，加 `-fsanitize=thread`。
2. 自旋锁与原子操作用 TSan 认识的实现（`__atomic` 内建）。
3. 先覆盖 vGIC：两个 VM 各两个 vCPU，注入、远端清除、CPU_OFF/ON、换入换出同时进行；收尾时核对不丢、不串。
4. 再覆盖生命周期与中断来源：拆除、看门狗、虚拟串口、直通线。
5. TSan 报告逐条判定：真竞态给出失败用例并修；有意的无锁读，写方改成 relaxed 原子 store。

## 不做

- 用 TSan 证明 arm64 弱内存序正确：它只检查 happens-before，跑在 x86 上，不模拟弱序。
- 在 QEMU 里跑 KCSAN 之类的内核工具。

## 测试怎么搭

两个新测试都进 `make host-test`：

| 测试 | 真代码 | 假的部分 | 检查 |
|---|---|---|---|
| `vgic_race_test` | `vgic.c`、`vgic_v3_mmio.c`、`vgic_sgi.c`、`vgic_lr_place.c` | 每个 pCPU 的 ICH_* 寄存器和 guest 的虚拟 CPU 接口（每线程一份）、物理 GIC、arch hook | 无数据竞争；中断只到自己的 VM、不多于发送次数；清除之后不再送达；最后一次清除之后发的，收尾时一定送达；一个 vINTID 在一个 pCPU 上至多占一个有效 LR |
| `irq_shut_race_test` | `vm_lifecycle.c`、`virq.c`、`ptdev.c`、`irq_owner.c`、`vuart.c`、`vwdt.c`、`hv_timer.c` 等 | arch 层：raise 只记进每 VM 一个计数，`vcpu_arch_destroy` 清它 | 无数据竞争；从 `vcpu_arch_destroy` 到下一次 `vm_arch_create` / `vm_arch_reset`，没有中断到达 |

- **一个线程就是一个 pCPU**：`tests/host/arch/percpu.h` 的 `host_this_percpu` 在 `-DHOST_PERCPU_TLS=_Thread_local` 时每线程一份；别的测试不受影响。
- **布局**：两个 VM 各两个 vCPU，交叉放在两个 pCPU 上，和 `vgic_fuzz_test` 一样。guest 侧随机做 ack、EOI、使能、pend、清除、优先级、路由、两种帧的读写、SGI；设备随机注入 SPI；vCPU 换入换出、阻塞、CPU_OFF、CPU_ON；别的 pCPU 发来的 kick 随到随取。
- **不给被测代码加同步**：测试的时钟和计数全用 relaxed。kick 用 release/acquire 的位图，对应真机“dsb 之后发 SGI”的先后关系；状态迁移用 CAS，和 `vcpu_state.c` 一致。
- **锁**：`hypervisor/include/spinlock.h` 的 ticket lock 全是 `__atomic`（acquire/release），TSan 看得懂，真代码一行不改。`tests/host/vgic_race_spinlock.h` 是 x86 的 arch hook，多一个钩子：下一次拿某把锁时先跑一段测试代码，定向用例用它把另一个 pCPU 的写入放进指定窗口。
- **TSan 而不是 ASan**：两者不能同时开。规则用 `$(filter-out $(HOST_SAN),...)` 去掉 ASan/UBSan，换成 `-fsanitize=thread -Wno-tsan -pthread`。
- **`setarch -R`**：6.x 内核的 mmap 随机化让这个 TSan 一启动就报 `unexpected memory mapping`，所以用 `setarch $(uname -m) -R` 关掉 ASLR 运行，`TSAN_OPTIONS=halt_on_error=1`。
- **缺 TSan 时 SKIP**：先编译并运行一个空程序探测。编译器没有 TSan 运行库，或 `setarch -R` 被拒（有的容器会拒），两个测试都打印一行 `SKIP`（GitHub 上是 `::warning::`），继续往下跑，不算失败也不算通过。
- **抑制文件** `tests/host/vgic_race.supp` 现在是空的，只写了规则：一个写不成原子的无锁读，才以 `race:<函数>` 加进来，并写明理由。

参数：`VGICRACE_OPS`（每线程步数，默认 20000）、`VGICRACE_ROUNDS`（默认 4）、`VGICRACE_SEED`、`VGICRACE_TRACE`（打出被破坏的那次清除之前的事件）；`IRQSHUT_OPS`（拆除次数，默认 5000）、`IRQSHUT_SEED`。线程调度不固定，同一种子不能重放。

## TSan 证明什么，不证明什么

证明：在实际跑到的那些执行里，同一个字上的两次访问（至少一次是写）都有 happens-before（锁或 `__atomic`）。

不证明：
- **arm64 的弱内存序**：测试在 x86 上编译运行，TSan 按 C11 的 happens-before 判断，不模拟 arm64 的重排。
- **汇编**：sysreg 垫片把 `asm` 宏定义掉了，isb/dsb 在 host 构建里不存在。它们管的是单个 PE 的系统寄存器顺序；跨 CPU 的顺序靠锁和 `__atomic`，这一部分测试看得到。
- **`__atomic_thread_fence`**：TSan 不建模（gcc 报 `-Wtsan`，规则加了 `-Wno-tsan`）。靠 fence 配对的普通访问可能被误报；本片的报告里没有这种。
- **死锁 / 锁顺序**：ticket lock 不是 pthread mutex，TSan 不把它当锁，不做锁顺序检查。RED 试过给它加 `__tsan_mutex_*` 注解（`red/deadlock/`），没有纳入（推断：最终提交里没有这段代码）。
- **没跑到的交错**：结果只覆盖调度器碰巧排出的交错，不能证明没有竞争。

## 发现

| # | 后果 | 怎么发现 | 修复（784de714 时的哈希） |
|---|---|---|---|
| T1 | CPU_OFF 之前发给旧上下文的 SGI，在 CPU_ON 之后投给新 guest | TSan 每次短跑都报；记账抓到一次复活（`red/traces/sgi7-resurrected.txt`） | bd024299 |
| T2 | 远端 ICPENDR / ICACTIVER 丢失，清掉的中断仍会送达 | TSan 每次都报（读代码确认后果）；记账没单独挑出来 | 5eb76af4 |
| T3 | 一次 flush 手里有同一 vINTID 的两份副本时，清除只盖住一份 | 长跑记账，约每 3 次 1 次；加 `lr_clr` 追踪点定位（`red/item4/trace-spi58-two-copies.txt`） | ca47dd35 |
| T4 | 无锁读的字，写方用普通 store：C11 的数据竞争，编译器可以撕裂或重读 | TSan，RED 时先放进抑制文件 | 29a328df |
| T5 | CPU_OFF 转交副本时，落在中间的清除盖不住它 | 修完 T1–T3 后的 D 上长跑（推断，见下）；定向用例用锁钩子固定窗口 | 385c6e3f |

### T1：CPU_OFF 之前的 SGI

- 交错：发送者在 `sgi_lock` 下读 `sgi_pending`（里面有 CPU_OFF 之前发来的 SGI）→ 新上下文的 load 里 `vgic_init` 不拿锁写 0 → 发送者把旧值或上新位写回。原来的注释只承认“并发发送者的位可能丢”，没想到反方向。
- 修复：`vgic_init` 用 `vgic_sgi_clear_pending` 清队列，在锁里。清除之后发的 SGI 属于新上下文，和发给刚上电的 PE 一样。
- 代价：每次 vCPU load 拿一次全局 SGI 锁，不在任何退出路径上。

### T2：远端清除写进没人再读的保存 LR

- 交错：目标不是任何 pCPU 的当前 vCPU 时，原来的远端路径先读目标 pCPU 的 `cur_vcpu`，再对保存的 `ich_lr[]` 做 compare-and-swap；换入的一侧是写 `cur_vcpu`、fence、再读保存的 LR。即使按顺序一致性，也会出现下图的顺序。
- 修复：只有调用者自己的当前 vCPU 才改 live LR。其余 vCPU，不管在别的 pCPU 上运行还是换出，都只记 `lr_clr`，由它自己的 pCPU 在 kick 或下一次 `vgic_restore` 时执行；flush 把副本移出列表时先取走记录，之后的新 pend 撤回记录。新规则：**一个 vCPU 的列表（live 或保存的）只由它自己的 pCPU 写**。ISPENDR / ISACTIVER 读回时，去掉已记着清除的副本，guest 读到的清除是立即生效的。
- 代价：compare-and-swap 循环离开 MMIO 路径；在别的 pCPU 上换出的 vCPU 现在也会收到调用方本来就会发的 kick。

```mermaid
sequenceDiagram
    participant A as 发起方 pCPU0（vCPU0 写 ICPENDR）
    participant S as vCPU1 保存的 LR
    participant B as pCPU1（换入 vCPU1）
    Note over A,B: 修复前
    A->>A: 读 percpu[1].cur_vcpu：不是 vCPU1
    B->>B: cur_vcpu = vCPU1，fence
    B->>S: 读保存的 LR，写进 live LR
    A->>S: compare-and-swap 清掉 SPI：成功
    Note over S: 这份没人再读，下次 save 覆盖它
    B->>B: guest 收到已清掉的 SPI
    Note over A,B: 修复后：只有 vCPU1 自己的 pCPU 写它的列表
    A->>A: vCPU1.lr_clr 记下 SPI，kick pCPU1
    B->>B: kick 或 vgic_restore：vgic_lr_clear_asked 清 live LR
```

### T3：一次 flush 里的两份副本

- 交错：flush 手里可以有同一 vINTID 的两份：被挤出的那份，和一个新 pend、从待决集合取出却没放下的那份。放回时第一份取走记着的清除被丢掉；第二份找不到记录，回到待决集合，清除之后又送达。
- 修复：`lr_clr_drop` 也丢掉一份 vINTID 被同一次 flush 里已取走的清除盖住的副本。定向用例 `case_clear_two_copies`。
- 代价：只对要回待决集合的副本，扫至多 14 项。

### T4：无锁读的字用普通 store

- 读方：`vgicv3_irq_enabled`（使能、分组、CTLR 位）、`vgic_spi_any`（SPI / LPI 待决集合）、GICR 写入的 drain 检查（SGI 队列），以及 ISPENDR / ISACTIVER 读另一个 vCPU 的保存 LR 和手动 pend 的 vtimer。都是 relaxed 原子 load，写方持锁（列表是在自己的 pCPU 上）却用普通 store。
- 修复：写方改用 relaxed 原子 store（列表在每次 save、flush、load、拆除时）；读-改-写仍在锁里，读到旧值仍由写方自己的 flush 或 kick 纠正。VM 停着时跑的复位路径保留普通 store。arm64 上 relaxed store 就是同一条 `str`，没有代价。抑制文件因此清空。

### T5：CPU_OFF 改路由的转交窗口

- 交错：`vgic_cpu_off` 把列表里的 SPI 交给现在的路由目标：原来先取走记在下线 vCPU 上的清除，再经 `vgic_inject_spi` pend 到目标上。两步之间来的 ICPENDR 把清除记在下线 vCPU 上（已取过），再清目标的待决集合（还没 pend），于是清除之前的副本在清除之后送达；inject 还当作新发送撤掉了目标自己的记录。这就是 vGIC 随机测试缺口 4 的 `shortcut:`。
- 怎么发现：这片的过程记录里，修 T1–T3 之后 D 上 984 次长跑有 2 次“清除之后送达”（`green/d-long/vg2.log`，种子 200292、200470）；加了窗口探针的 312 次里，探针命中 52 次，没有失败。把这两次失败归到这个窗口是推断，失败输出里没有 trace。
- 修复（385c6e3f）：取记录和 pend 在目标的 `spi_lock` 下的同一段里做。ICPENDR 先在下线 vCPU 上记清除，再在这把锁下清目标的集合，所以要么清掉这次 pend，要么留下记录给 take。目标自己的记录不动：这份副本不是新发送。pend 之后的 notify 从 `vgic_inject_spi` 拆出来。不会同时持两把 `spi_lock`。定向用例 `case_clear_cpu_off`：锁钩子让 ICPENDR 正好落在下线 vCPU 取完记录、拿目标锁之前，要求副本消失、清除之后的发送仍然送达。
- 代价：退出路径不变；CPU_OFF 对每份转交的副本拿一次目标锁，和原来一样。

### guest 看得到的容忍

测试按代码写明的行为放过下面几种，guest 也可能看到：
- **清除与 restore 之间的发送**：清除记在换出的 vCPU 上、它还没换入时，又来一次发送会撤回记录，它错过的那份旧副本可能送达一次。和清除一个在别的 pCPU 上运行的 vCPU 一样。
- **清除与改路由重叠**：清除进行中改了 IROUTER，可能把一份副本移到清除后面（distributor 写明的边界）。测试只记最后结束的那次改路由（`shortcut:`），重叠一次之后又来一次就不放过。RED 在修完 T1–T3 的 96 次长跑里见过 1 次（`red/item4/trace-spi63-reroute.txt`），把它判作这种情况，据此加了容忍（推断：文件名和补丁名，没有判定文字）。
- **换出 vCPU 的直通副本**：ICPENDR / ICACTIVER 对它的 HW 副本，物理 SPI 在 vCPU 换入时才 deactivate，不在写入时。阻塞的 vCPU 上 Active 的 HW 副本，物理 SPI 一直 Active 到它再运行（或 VM 销毁）。

## 怎么写这类测试、怎么判报告

写：
1. 只假最底层（每 pCPU 的寄存器、物理设备、arch hook），每个线程一份；被测的锁和原子用真代码。
2. 测试自己的同步只能对应真机已有的先后关系（kick 对 dsb + SGI），其余记账一律 relaxed，否则会替被测代码补上它缺的同步。
3. 用一个所有事件共享的时钟记区间：发送的开始和结束、清除的开始和结束、送达的时刻。“清除之后送达”要求所有发送都在清除开始前结束、送达在清除结束之后且之后有过 kick 或 restore。
4. 失败时打出清除之前的事件（`VGICRACE_TRACE`），种子不能重放，要靠 trace。
5. 长跑找到的窗口，用锁钩子写成定向用例，让短跑稳定变红。
6. 每个修复单独还原，测试必须失败；再植入几种典型错误（去锁、普通 `|=`、拆除顺序颠倒），确认能找到。

判 TSan 报告：
- 两边都是普通访问：真竞争，找该拿的锁或改顺序，先写失败用例。
- 一边 relaxed 原子、一边普通访问：C11 的数据竞争。无锁读是有意的，就把写方改成 relaxed 原子 store，不抑制。
- 涉及 `__atomic_thread_fence` 配对：可能是误报，读代码确认后才能抑制。
- 报告落在测试自己的代码里：先修测试。
- TSan 只说“这次执行里有竞争”，不说 guest 看到什么；后果要靠记账或读代码，比如 T2 是读代码确认的。

## 植入的竞争

RED 时（58bad7be 上的测试，修复之前）：

| 植入 | 发现方式 | 找到所需时间 |
|---|---|---|
| `vgic_inject_spi` 去掉 `spi_lock` | TSan，3/3 | 第一轮之内（整次 ≤4.6 s，主要花在打印报告上） |
| `lr_clr` 记录改成普通 `\|=` | TSan，3/3 | <0.8 s |
| `vm_reset` 里 `irq_shut` 挪到复位之后 | TSan + 拆除期间到达，3/3 | <3.6 s |
| `vuart_rx` 去掉 `irq_lock` | TSan 3/3；拆除期间到达 1/3 | <1.6 s |
| ICPENDR0 先清后记 | 只有记账 | 长跑约 12 s 一次 |

修复之后（`green/mutants3.log`，每项至多 10 次短跑）：前四种植入都在第 1 次被抓到。ICPENDR0 先清后记在 6 个种子里 4 次失败（运行规模日志没写），不植入的 6 次都通过（`green/plant-icp0*.log`）。所以 vGIC 随机测试里“先记清除再清集合只靠评审”这一条，现在长跑看得到，短跑仍看不到。

逐个还原修复（`green/mutants3.log`）：
- `vgic_race_test` 抓到 T1、T2（保存 LR 的 compare-and-swap、restore 不执行记录）、T3、T4 的三处写方，都在第 1 次。
- 上一片的 13 个 vGIC 修复，`vgic_fuzz_test` 全部抓到。
- 两个只给 `vgic_fuzz_test` 跑的变体（restore 不执行记录、同一 flush 去重）存活：单线程的模型看不到，由 `vgic_race_test` 抓到。
- `mutants.py` 里有 T5 的两个变体（取记录不在锁里、pend 之后不 notify），都被抓到（`mutants6.log`）。33 个变异抓到 31 个，剩下 2 个只有 vGIC 随机测试抓不到，由竞态测试抓到。

## 运行次数

| 运行 | 规模 | 结果 |
|---|---|---|
| `make host-test` 的短跑 | `vgic_race_test` 4 轮 × 20000 步 × 2 pCPU；`irq_shut_race_test` 5000 次拆除 | 每个提交 PASS（`green/percommit*.log`，52af55a9、1629f6de 及之前的哈希） |
| 短跑重复 | 三组各 50 次 | 均 0 失败（`green/fifty*.log`；日志没写是哪棵树） |
| D 上长跑，修 T5 之前 | 984 次 × 4 轮 × 200000 步 | 2 次失败（见 T5） |
| D 上长跑，加窗口探针 | 312 次 | 0 失败，探针命中 52 次 |
| D 上长跑，修 T5 之后 | 108 次 | 0 失败 |
| D 上拆除长跑 | 62 次 × 100000 次拆除 | 0 失败 |
| RED 长跑，修 T1+T2 | 80 次 | stale 合计 19（`red/item4/long-run-counts.txt`；归到 T3 是推断） |
| RED 长跑，修 T1–T3 | 96 次 | stale 1（改路由重叠，见容忍） |
| `vgic_fuzz_test` 扫种子 | 1200 个种子 × 20000 步 | 0 失败（`green/fuzz-sweep2.log`） |

D 上长跑各组对应的树，是按日志名和时间推断的。

## 验证

- `make host-test`：每个提交都通过；两个 TSan 测试在最终提交上各跑 50 次，全部通过。
- D 上多线程长跑（每次 20 万步）：修 T5 前 984 次里 2 次失败，修后 1318 次全部通过。
- D 上门禁（`make test`、`make test-linux` 等）：全部通过（跑在 381ac707 上，最终提交只多一个 host 用例，`hypervisor.bin` 相同）：`make test`、`make test-linux` 3 次、`test-hsm-fuzz`、30 分钟长跑、`dm_tee`、`test-x86` svm。两个 TSan 测试在本机和 D 上都真正运行，没有 SKIP。过程记录里，第一次 `make test` 在 `test-qemu-preempt` 失败：“GICR_ICPENDR0 clears an SGI in a switched-out vCPU's saved LR”一行没出现（这正是 T2 改动的路径，见[保存 LR 的清除用例](2026-12-13-arm-vgic-saved-lr-clear-test.md)）；之后两次 `ALL PASS`，`make test-linux` 一次 PASS。日志没写是哪棵树。
- RK3588：通过，用了 2 次上电。Linux 回归正常；VM1、VM2 各做 20 次 CPU 下线再上线，网卡和磁盘中断没有丢。VM1 网卡中断比发送完成少 17 次，单独对照后确认是驱动一次中断处理两个完成，不做热插拔时也有。
- 独立评审：第一轮的折叠已并入（ISPENDR 读回去掉已记着的清除、读回用例 `case_clear_saved_read`、列表的 relaxed store）；第二轮复看：PASS，补了一个定向用例 `case_clear_keeps_target_record`（目标自己记着的清除不能被撤掉）。

## 已知缺口

1. **HW 链接的线**：测试不绑直通，HW 副本的 deactivate 和换入时才 deactivate 的路径没有并发覆盖。电平线同样没有（`virq_eoi` 是断言不到达的桩）。
   2026-12-26 补：`vm_vgic_race_test` 在运行中的 guest 上绑定、释放一条直通边沿 SPI，检查 HW 链接的 LR 只链本 VM 持有的线，见[第二步](2026-12-26-host-race-hypercalls.md)。换入时才 deactivate 的路径和电平线仍没有覆盖。（2026-12-27 补：电平直通线已在 `vgic_race_test` 里，见[vITS 多线程测试](2026-12-27-vits-race-test.md)。）
2. **LPI / vITS**：`vits_present` 返回 false，LPI 不在测试里。
   2026-12-27 补：已接上真实的 vITS 和两条 HW 链接的直通线（边沿、电平），修了 3 处，见[vITS 多线程测试](2026-12-27-vits-race-test.md)。
3. **PMU**：`vm_arch_pmu` 返回 false，PPI 23 的转交路径不在测试里。
4. **`gic_spi_disable` 等 RWP**：物理 GIC 是假的；这个循环没有上限，真 GIC 不清 RWP 时 EL2 会一直转，测试看不到。
   2026-12-28 补：已加 10 s 上限，由 `gic_v3_test` 覆盖，见[等硬件的上限](2026-12-28-bounded-hw-waits.md)。这里的物理 GIC 仍是假的。
5. **生命周期这边**：hypercall 注入（IRQLINE / INJECT_MSI 在 `hypercall.c` 里是 static）、MSI 直通、Stage-2 map/unmap、VM 复位与 vGIC 并发、vtimer 的并发路径都没接进来。
   2026-12-26 补：hypercall（含 IRQLINE / INJECT_MSI、MEM_REGION、直通分配）、VM 复位与销毁和 vGIC 并发已由[第二步](2026-12-26-host-race-hypercalls.md)覆盖，修了 4 处锁外读。仍没有：真正的 `stage2.c`、vtimer、~~vITS / LPI~~、静态 VM 的重启。（2026-12-27 补：vITS / LPI 已接上，见[vITS 多线程测试](2026-12-27-vits-race-test.md)。）
6. **弱内存序与汇编**：见上一节。
7. **x86**：vLAPIC / vIOAPIC 没有对应的并发测试；`irq_shut_race_test` 测的是通用代码。
