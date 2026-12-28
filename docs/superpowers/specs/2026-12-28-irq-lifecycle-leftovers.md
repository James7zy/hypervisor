# 中断投递与 VM 生命周期的遗留缺口：分诊与 PPI 27 修复

- 状态：完成
- 基线：develop 5b4fd1c8，行号都是基线的；路径省略 `hypervisor/arch/arm64/`
- 来源：[清除之后仍投递](2026-12-27-vgic-late-clear.md)、[唤醒与使能的次序](2026-12-28-sched-wake-order.md)、[中断状态缺口](2026-12-26-irq-state-gaps.md)、[直通 LR 撤回](2026-12-25-arm-pt-lr-withdraw.md) 的“已知缺口”
- 实验（一次性，不提交）：`rk3588-gates/irqleft/arch/exp/`：用例 `cases.inc`，develop 结果 `dev.txt`，草图 `sketch-*.diff`，草图结果 `fixed.txt`
- 提交：9a6b506a（P1）、24cfb9b2（P2）、6a9490e1（测试）
- 调试记录：[PPI 27 的使能与停用](../../debug/2026-12-28-ppi27-mask-and-active.md)
- 日志：`rk3588-gates/irqleft/red/`、`green/`

## 结论

1. **没有找到普通 guest 能用来卡住 pCPU 或破坏别的 VM 的缺口。** 唯一伤及别的 VM 的是 SYSTEM_OFF 窗口，它还要求 Service VM 恰好在约一次 IPI 之内换主，后果是新主人的一次中断被提前停用。
2. 修了两处，都是 PPI 27（vtimer）的，因为它不走待决集合，别的 PPI 的规则没有覆盖它：
   - **P1**：从别的 vCPU 的帧使能 PPI 27，会丢；其中一种交错下，再切换多少次也不恢复。
   - **P2**：写 `GICR_ICACTIVER0` 不停用 Active 的 vtimer。**Linux 走得到**：在时钟中断里 panic 再进 kdump，新内核收不到时钟（推断，见下）。
3. 其余接受或留给后续，见“后续清单”。没有要用户决定的事。

证据等级：**复现** = host 上用产品 vGIC 代码确定地复现；**读** = 读代码；**推断** = 由代码或手册推出，没有观察到。QEMU 上只复现了 P2（A6）；真机上一项也没有观察过。

## 分诊

| # | 缺口 | 还在吗，在哪 | 谁能触发 | 代价 | 证据 | 裁定 |
|---|---|---|---|---|---|---|
| 1a | 两个 vCPU 同时 CPU_OFF，其间有清除：丢一次新 SPI | 在。`vgic/vgic.c:746`（`off_hand`）按下线 vCPU 的记录丢副本 | ≥ 3 个 vCPU 的 guest，还要两次改路由正好落在窗口里。现有静态配置都是 2 个 vCPU；Linux 一次只下线一个 | 本 VM 丢一次中断 | 复现（第二次改路由只做到“写完 IROUTER、还没搬集合”；去掉清除的对照不丢） | 接受，后续 3。2026-12-28 补：**已修** 6ce225dd |
| 1b | 改路由与清除重叠：多一次边沿 | 在。`vgic/vgic_v3_mmio.c:262`（`vgic_post_run`）在 `vgic_lock` 外搬副本 | 2 个 vCPU 的 guest | 本 VM 多一次中断，驱动本来就要容忍 | 读 | 接受，后续 3。2026-12-28 补：复现，**已修** 6ce225dd |
| 1c | 转交的跳数上限 | 在。`vgic/vgic.c:769`（`off_move`）最多 `VCPUS_PER_VM`（4）跳 | 每一跳都要碰上一次改路由和一个正在下线的 vCPU | SPI 等到那个 vCPU 再次上线 | 读 | 接受，已有 `ponytail:` 注释。2026-12-28 补：上限已不存在，6ce225dd |
| **2a** | 从别的帧使能 PPI 27 会丢 | 在，三处：`vgic/vgic.c:1146`、`:1205`，`irq/irq_handler.c:116-123`，见 P1 | 2 个 vCPU 的 guest；Linux 只写自己的帧 | 目标 vCPU 没有时钟，只伤本 VM | 复现两种交错；缺屏障是读 | **已修** 9a6b506a |
| 2b | `GICR_ICACTIVER0` 对睡着的 vCPU | **没有缺陷**：会唤醒，切入后副本离开 LR | — | — | 复现为正常 | 已补测试（A5） |
| 2c | 睡着的 vCPU 的直通电平线停在 Active | **没有缺陷**：会唤醒，切入后物理 SPI 停用 | — | — | 复现为正常 | 已补测试（A5） |
| **2d** | `ICACTIVER0` 不管 PPI 27（分诊时发现，属候选 2） | 在，`vgic/vgic_v3_mmio.c:833`，见 P2 | 任何 guest，写自己的帧 | 这个 vCPU 的时钟不再来，直到重新上线 | 复现（host 与 QEMU）；kdump 是推断 | **已修** 24cfb9b2 |
| 3a | `gic_spi_disable` 等 RWP 没有上限 | 在。`irq/gic_v3.c:186` | guest 触发不了：RWP 只由硬件清；三处调用都持 `pt_lock`，本工程不会有别人不停写 GICD 让它清不掉。只有 GIC 坏了才会 | 本 pCPU 在 EL2 无声地转，握着 `pt_lock`；别的 pCPU 一碰直通 SPI 也卡住 | 读 | 后续 1 |
| 3b | 等 redistributor 唤醒没有上限 | 在。`irq/gic_v3.c:71`、`cpu/secondary.c:83` | 只在启动时 | 启动无声地停住 | 读 | 后续 1 |
| 3c | ITS、SMMU | **已有上限**：`irq/gic_its.c` 的 `its_send`、`iommu/smmuv3.c` 的 `sync` 超时后打印并停机；初始化超时则不用该硬件 | — | — | 读 | 关闭 |
| 4 | SYSTEM_OFF 窗口：`drained()` 把刚置 OFF、还在 guest 里跑的 vCPU 当作已确认 | 在。`common/irq/ptdev.c:54`（`drained`，在 `hypervisor/` 下） | 旧 guest 关机，同时 Service VM 释放并改派同一条线，都在 kick 落地之前 | 旧 guest 若正好 EOI，新主人的这次中断被提前停用。拆除不受影响：它要求已暂停且每个 pCPU 应答 | 复现（assign 返回 0，旧 LR 仍是 HW 链接）；后果是推断 | 接受，后续 4。2026-12-28 补：**已修** 5dbcab2e |
| 5 | `sched_vm_resume` 靠 LDAR 的次序 | `common/sched/sched.c:143`，现在**不是缺陷**：Makefile 没有 `-march` / `-mcpu`，编译器不会用 LDAPR；上一片的反汇编 `ldapr` 为 0 | 无 | 若改用 `+rcpc`：被暂停的 vCPU 可能不再入队 | 读；herd7 见上一片 | 接受，后续 5 |

xvisor 的 RWP 等待有上限，超时打印后继续（`drivers/irqchip/irq-gic-v3.c:146`），Linux 6.12.103 同样（1 s）。

## P1：从别的帧使能 PPI 27

PPI 27 是否屏蔽记在两处：vCPU 的 `timer_ppi_masked`，和物理 redistributor 的使能位。前者由写寄存器的 pCPU 改，后者两边都写，没有共同的锁。

| 交错 | develop | 恢复 |
|---|---|---|
| 切入：`vgic_restore` 读到“屏蔽”，别的 pCPU 清标志并打开物理 PPI，切入方随后关掉它 | 标志是使能，物理是关 | 下次切入。独占 pCPU 的 vCPU 没有下次 |
| 中断处理：PPI 27 到来，读到“屏蔽”，别的 pCPU 使能，处理函数随后调 `vgic_vtimer_mask(…, true)` | **连标志也被改回屏蔽** | 不恢复，直到 guest 再写一次使能 |
| `vgic_vtimer_mask` 写标志与写物理使能之间没有屏障 | 处理函数可能读到旧标志，又屏蔽 | 同上（推断） |

```mermaid
sequenceDiagram
    participant E as vCPU 0：写 vCPU 1 帧的 ISENABLER0
    participant H as vCPU 1 的 pCPU：el2_irq_handler
    participant R as 物理 redistributor
    Note over H,R: 先前 vCPU 0 写过 ICENABLER0：标志 = 屏蔽，物理仍开着
    R->>H: PPI 27
    H->>H: 读标志：屏蔽
    E->>E: 标志 = 使能
    E->>R: 打开 PPI 27
    alt develop
        H->>H: 标志 = 屏蔽（盖掉 vCPU 0 的写）
        H->>R: 关掉 PPI 27
        Note over H,R: guest 看到已使能，时钟再也不来
    else 修复后
        H->>R: 关掉 PPI 27（末尾有 dsb sy），不写标志
        H->>H: 再读标志：使能
        H->>R: 打开 PPI 27，线仍高，马上再来
    end
```

**设计**：本 pCPU 只“套用”标志，从不替 guest 写它。

- 新函数 `vgic_vtimer_apply(v, fired)`（`vgic/vgic.c`，在 v 自己的 pCPU 上调）：
  1. `fired` 为真时先把 `vtimer_masked[c]` 置假：PPI 刚来过，说明物理是开的，缓存可能是旧的“屏蔽”；
  2. 读标志，与缓存相同就返回；
  3. 更新缓存，写物理使能（`gic_ppi_set_enable` 末尾有 `dsb sy`）；
  4. 若刚才是屏蔽，**再读一次标志**，已变成使能就把缓存改回并打开。
- `vgic_restore` 里现有的那段换成 `vgic_vtimer_apply(vcpu, false)`。
- `irq_handler.c` 的“被屏蔽”分支换成 `vgic_vtimer_apply(current_vcpu(), true)`。VENG1 未开的那个分支不动，它确实要置标志。
- `vgic_vtimer_mask`：写标志之后、写物理使能之前加 `dsb_ish()`。改掉函数上方的 `shortcut:` 注释。

为什么够：使能方是“写标志，屏障，开物理”；套用方是“关物理，屏障，读标志”。套用方若读到旧标志，使能方的“开”就在“关”之后。不用循环：第 4 步之后若又被别的帧屏蔽，那只写标志，下一次 PPI 到来时再套用。

**没有覆盖的一处**：中断处理的 VENG1 未开分支仍直接把标志写成屏蔽，可能盖掉同时到来的跨帧使能。所以 P1 不等于每一次跨帧使能都安全：目标 vCPU 的 group 1 还关着时仍会丢，见后续 2（读，未复现）。

**放弃**：让套用方拿 `vgic_lock`。中断处理和切入都要多一把全 VM 的锁；重读一次就够。

## P2：`ICACTIVER0` 停用 vtimer

`vgicr_write_sgi` 的 `VGICR_ICACTIVER0` 只调 `lr_clear`，它只看 LR1–LR3，而 vtimer 只在 LR0。于是 LR0 和物理 PPI 27 都停在 Active，电平再高也不触发。

Linux 6.12.103 的路径：softlockup、RCU stall 等在时钟中断里 panic → `machine_kexec_mask_interrupts` 对每个中断写 ICACTIVER；写成功就**不再 EOI**（`kernel/irq/kexec.c`）→ kdump 内核的 `gic_cpu_config` 又写一次 `ICACTIVER0`，然后使能 PPI 27 → 时钟不来。
由源码推断；门禁用的 guest 内核没有验证过 kdump。KVM 处理这一位，并停用物理中断（`vgic_hw_irq_change_active`）。

**设计**：新函数 `vgic_vtimer_clear_active(v)`，放在 `vgic_vtimer_set_pending` 旁边：LR0 有 Active 就清掉这一位，写回影子和 LR0；若是 HW 链接再 `gic_deactivate(27)`。Pending 不动。`VGICR_ICACTIVER0` 在 `val` 含第 27 位**且是当前 vCPU 自己的帧**时调它，与 `ISPENDR0` / `ICPENDR0` 的写法一致。
写别的 vCPU 的帧仍忽略，留 `shortcut:` 注释：那个 LR0 不在本 pCPU 上，Linux 只写自己的帧。

设计模式：两处都沿用现有的“本 pCPU 才写自己的 LR 和缓存”，不加新结构。

## 范围

- 产品：`vgic/vgic.c`、`vgic/vgic.h`、`vgic/vgic_v3_mmio.c`、`irq/irq_handler.c`，共 +57 −18。
- 测试：`tests/host/` 的 `vgic_race_test.c`、`vgic_race_spinlock.h`、`vgic_fuzz_test.c`、`vgic_mmio_test.c`；`tests/svm/` 的 `vtimer`、`psci` 各多一行期望。门禁的测试清单不变。
- **没做**：hypercall ABI、`common/`、x86；后续清单里的各项；PPI 27 的 `ISACTIVER0`。

## 验收结果

host 用例在 `vgic_race_test.c`。T 是 VM 0 的 vCPU 1，E 是 vCPU 0；VM 1 的 vCPU 与 T 共用 pCPU 1。

| # | 用例 | 修复前 | 修复后 |
|---|---|---|---|
| A1 | T 屏蔽 PPI 27，切走再切回；切入时 E 写 T 帧的 `ISENABLER0`。切入后立即要求物理开、标志为使能 | FAIL | PASS |
| A2 | E 先写 `ICENABLER0`（只记标志），PPI 27 到来；套用屏蔽时 E 再写 `ISENABLER0`。要求同上 | FAIL | PASS |
| A2b | 同 A2，E 不使能：物理关、标志仍为屏蔽；之后 E 使能，物理开 | PASS | PASS |
| A3 | E 写 `ISENABLER0`：至少一道屏障落在“标志已是使能、物理还关着”时 | FAIL：0 道 | PASS |
| A4 | T 的 vtimer 是 HW、Active，T 写 `ICACTIVER0`：LR0、影子、物理 PPI、`ISACTIVER0` 都不再 Active | FAIL | PASS |
| A4b | (a) 软件 LR0，Active + Pending：只剩 Pending，不碰物理；(b) 只有 Pending：不变；(c) E 写 T 的帧：两个 LR0 都不变 | (a) FAIL，(b)(c) PASS | PASS |
| A5 | T 睡着：E 清它的直通电平 SPI 或 SGI 3 的 Active，T 醒来，切入后生效 | PASS | PASS |
| A6 | QEMU `vtimer`：处理函数写 `ICACTIVER0`、不写 DIR，下一次时钟恰好来一次 | FAIL，10 / 10 次 | PASS，10 / 10 次 |
| A7 | QEMU `psci`：vCPU 0 屏蔽 vCPU 1 的 PPI 27，到期后不送达，使能后送达一次 | PASS，10 / 10 次 | PASS，10 / 10 次 |

- A1、A2 的 E 各停在两处：T 刚读完标志，和关物理即将生效时。前者靠新加的钩子：`vgic_race_spinlock.h` 拦下对 `bool` 的原子读。只有前者能看到标志被写回屏蔽。
- 修复前 `vgic_race_test` 共 8 处失败，连跑 10 次都相同（`red/base-race-10.log`）。

**会假通过的写法**：A1 再切换一次才看（那时已自愈），或没先切走（缓存相同，不写物理）；A3 只挂第一道屏障（那是 `isenabler0` 之后已有的 `dmb`）；A4 只看 `ISACTIVER0`；A4b(c) 里 E 的 LR0 是空的；A6 仍写了 DIR。

## 变异

host 上 26 个，25 个被杀死，1 个等价（`green/mutants.txt`）。杀死它们的都是 `vgic_race_test` 的定向用例，其中 1 个 `vgic_mmio_test` 也能杀；`vgic_fuzz_test` 一个也杀不死。

- 套用与屏障（P1）14 个，含等价的一个：去掉重读、重读放在关物理之前、只在一条路径上重读、替 guest 写标志、`fired` 不清缓存、总是重新打开、从不关、去掉或前移屏障、跨帧使能只记标志等。
- `ICACTIVER0`（P2）9 个：不停用物理 PPI、只改影子或只改 LR0、软件 LR0 也停用物理、连 Pending 一起清、不看第 27 位、不看是不是自己的帧等。
- ICACTIVER 不唤醒睡着的 vCPU 3 个：由 A5 和原有用例杀死。
- **等价的一个**：重新打开时不改回缓存。陈旧的“屏蔽”至多多来一次 PPI 或多写一次使能。

QEMU 上另跑 3 个（`red/qmut.txt`）：

| 变异 | 结果 |
|---|---|
| 不停用物理 PPI（host 也能杀） | `vtimer` 失败 |
| 屏蔽分支改成照常送达 | `psci` 失败；host 测试看不到这个分支 |
| **处理函数里的 `vgic_vtimer_apply` 改回 `vgic_vtimer_mask(…, true)`** | **两个用例都通过** |

所以处理函数的那一行没有任何测试覆盖：host 测试不编译 `irq_handler.c`，直接调 `vgic_vtimer_apply`；QEMU 上没有办法固定竞态的时机。这一行靠评审。

## 验证

- 构建：qemu_virt、RK3588、x86 SVM / VMX 都是 0 警告，arch 边界检查 PASS。`make host-test` 三个提交各自通过。
- 重复运行（修复后，0 失败）：`vgic_race_test` 随机 100 轮，`vgic_fuzz_test` 50 个种子。只说明没有回归，证据是 A1–A6。
- 反汇编（`green/disasm.txt`，qemu_virt 和 RK3588）：`vgic_vtimer_mask` 写标志之后、写物理使能之前是 `dsb ish`；`vgic_vtimer_apply` 关物理之后重读标志；`ldapr` 为 0。
- 实现阶段在 D 上（同一组提交，叠放之前）：`make test` ALL PASS，含 A6、A7 的两行；`make test-linux` 1 次 PASS。
- **最终门禁（D）**：在堆叠头 6a9490e1 上跑，本片三个提交在最上面，下面是 hypercall 一片（`rk3588-gates/stack4/gate/`）。`make test` 1025 s，ALL PASS，含 A6、A7 的两行；`make test-linux` 2 次 PASS，402 s 和 404 s；长跑 1801 s，30 次采样，SOAK PASS；host-test 137 s。三个提交各自构建 0 警告、host-test 通过；反汇编结论与上面相同。
  x86（本片没有改）：`test-x86`、`test-x86-dm`、VMX 的 `test-x86-linux` 都 PASS；SVM 的 `test-x86-linux` 第一次失败，重跑 PASS。失败是测试等不到 guest shell 的一行输出，不经 hypervisor 在普通 host 上也能复现（`rk3588-gates/lostline/arch/e3.txt`）。
- **RK3588**（`stack4/board/`，上电 1 次，驱动 rc=0）：PASS。VM1 和 VM2 各 20 轮 CPU1 下线、上线，0 失败；每轮上线后都查 CPU1 的时钟计数和绑在 CPU1 上的睡眠循环，40 轮都在前进。之后 2 s 内 CPU1 的时钟 VM1 8192 → 8560、VM2 10052 → 10601，内核日志无报错。VM1 直通网卡在各轮期间发包 2327 → 4401，中断 2327 → 4404。
  这只说明没有回归；P1、P2 在板上没有专门的用例。

## 已知缺口

1. 处理函数的那一行没有测试覆盖，见“变异”。
2. 屏障的强度没有动态测试，只有位置（A3）和反汇编。
3. kdump 没有跑过；P1、P2 在真机上没有专门的用例，板测只说明没有回归。
4. 别的 vCPU 使能之后马上又屏蔽时，物理 PPI 可能还开着，至多多来一次，处理函数不送达并关掉它。修复前也这样。
5. ~~VENG1 未开的分支仍可能盖掉同时到来的跨帧使能（后续 2）。~~（已关，见后续 2）
6. 关物理 PPI 的写是 Device-nGnRE，`dsb sy` 可能在提前应答时就完成；关掉之后读回一次寄存器可以堵上（推断，没有观察到）。
7. 对 HW、Active 的 vtimer 依次写 `ISPENDR0`、`ICENABLER0`、`ICACTIVER0`、`ICPENDR0`，会留下一次多余的时钟。
8. 手工 pend 的 vtimer 到来时，若别的 vCPU 刚屏蔽了它而线是低的，这一次可能丢。

## 后续清单（按优先级）

> 2026-12-28 补：第 1 项（缺口 3a、3b）已修，三处等待最多 10 s，到期打印 `BUG` 并停机，见[等硬件的上限](2026-12-28-bounded-hw-waits.md)。

1. **RWP 与 redistributor 唤醒加上限**（3a、3b）：三处共用一个有时限的等待，超时打印 `BUG` 并停机，同 `its_send`。不照 Linux 继续跑：返回后线可能已换主而旧使能还在。不放进本片：没有 guest 能触发，文件和原因都不同，`gic_v3.c` 还没有 host 测试。下次改这个文件时做。
2. **VENG1 关着时到来的时钟会一直屏蔽 PPI 27**（分诊时读到，未复现）：`irq_handler.c` 的第三个分支置标志，只有再写 `ISENABLER0` 才解除。这个写还有一个竞态：别的 vCPU 同时写 `ISENABLER0` 时，使能会被它盖掉。修这一条要两样一起解决。先使能 PPI 27、后开 ICC_IGRPEN1 是合法次序，这样的 guest 只收到一次时钟；Linux 若在 CPU_PM 里关 group 1（要有 idle-states 节点，现在没有）也会碰到。候选：像 KVM 一样照常 HW 链接；要先弄清当年“会卡在 Active”的情形，P2 可能已是它的一半。
   **2026-12-28 补：已修**，按这个候选，分支已删；QEMU 上先复现（[spec](2026-12-28-vtimer-group-off.md)）。
3. **一次搬一个副本，整跳都在 `vgic_lock` 内**（1a、1b）：ICPENDR 就不会落在一跳中间，`off_hand` 不必再看记录，代码更少（推断）。要重排现有的竞态用例。出现 3 个以上 vCPU 并且并发下线的 guest 时做。
   **2026-12-28 补：已修**（6ce225dd），1b 和跳数上限一并关掉。见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md) R1。
4. **SYSTEM_OFF 窗口**：每 vCPU 一个“已离开硬件”标志，触发条件见 `drained()` 的 `shortcut:`。
   **2026-12-28 补：已修**（5dbcab2e），`shortcut:` 注释已删。后果也在 host 上复现：旧 guest 的 EOI（由测试模拟）停用了新主人的中断。见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md) R2。
5. **`+rcpc`**：打开它之前，`sched_vm_resume` 在读 vCPU 状态前加全屏障，并重跑反汇编检查。
6. 写别的 vCPU 的帧的 `ICACTIVER0` / `ISPENDR0` / `ICPENDR0`，对 PPI 27 仍忽略。
