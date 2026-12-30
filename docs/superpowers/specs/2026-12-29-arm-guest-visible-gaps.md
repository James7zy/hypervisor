# ARM：guest 看得见的四个小缺口

- 状态：已实现；独立审查、共用门禁、RK3588 都通过，关卡② PASS，可以合入。日期 2026-12-29。基线 develop `b03e68d1`，行号都是基线的；实现叠在 `cfafb25c` 上；`A/` = `hypervisor/arch/arm64/`
- 来源：[wfx-exit-jump](2026-12-28-wfx-exit-jump.md) 缺口 5、[arm-debug-trace-gaps](2026-12-28-arm-debug-trace-gaps.md) 的两条、[stage2-model](2026-12-28-stage2-model.md) 缺口 3
- 风险：R2（每次 vCPU 阻塞都走这里）。时间盒：RED 与 GREEN 合计半天，到期未完成的记为已知缺口
- 证据：`hv-artifacts/rk3588-gates/armgaps/arch/`（下文只写文件名）

证据等级：**O** = 在 D 的 QEMU 11.1.4 上运行观察到；**H** = 用产品源码在 host 上跑过；**R** = 读源码或架构规则；**I** = 推断。

## 结论

| # | 缺口 | 谁碰得到，多严重 | 裁定 |
|---|---|---|---|
| 1 | 等 CNTP 的 WFI 在共用 pCPU 时不醒 | 用 EL1 物理定时器的 guest。Linux 不用。只挂住 guest 自己的 vCPU | **修唤醒**，只改 `vtimer.c`。投递 PPI 30 是新特性，不做 |
| 2 | `inject_undef` 不认识 FEAT_IDST | 今天没有人：走不到 | **不改**，保留缺口 |
| 3 | `s2_map` 收 2^40 到 2^48 的 PA | 今天没有人：所有调用方的 PA 都在 2^40 以下。万一发生，访问被硬件拒绝，不会映射到别的页 | **不改**，关闭：不是缺陷 |
| 4 | 链接的上下文断点没有测试 | 产品是对的 | **只补测试**，`debug.c` 加一段 |

四项都不破坏 VM 之间的隔离。产品改动一个 `.c` 文件。

## 1. 等 CNTP 的 WFI

### 实际行为

| 情形（guest 已使能 PPI 30，IRQ 屏蔽，CNTP 设在 50 ms 后，循环“WFI、读 ISTATUS”） | 基线 | 证据 |
|---|---|---|
| 独占 pCPU | 走得下去：10 ms 时间片中断结束硬件上的 WFI | O，`proto-a72.log` |
| 共用，邻居先睡下 | 同上，6 次 WFI，陷入 0 次 | O，`proto-a72.log` |
| 共用，邻居在忙 | **挂住**，10 s 后仍没有返回 | O，`proto-a72-cntp-busy.log` |
| IRQ 打开，等 PPI 30 的中断 | 200 ms 内没有收到，独占时也一样 | O，`proto-a72.log` |

所以缺口 5 里“邻居也空闲时同样”要看谁先睡：邻居先睡，本 vCPU 就独占，不陷入；本 vCPU 先 BLOCKED，才会一直睡。

**架构规则**（R）：会送到 PE 的 IRQ 是 WFI 的唤醒事件，不管 `PSTATE.I`。CNTP 到期、未屏蔽、PPI 30 已使能，真机上就结束 WFI。PPI 30 没使能时没有唤醒事件，真机上同样可以一直睡，不算缺陷。

**根因**：`vtimer_wake_arm`（`A/timer/vtimer.c:59`）只把 CNTV 的截止时间放进 `hv_timer`。CNTP 已经由 `cntp_save` 存进 vCPU，但没有人看。

**谁会碰到**：Linux 用 CNTV，不受影响；DM 和 x86 无关。两份 guest 设备树（`guest/arm64/*.dts`）都声明了物理定时器 PPI 14（INTID 30），所以按设备树选 CNTP 的其他系统会碰到。恶意 guest 得不到好处。

### 为什么不投递 PPI 30

这才是等中断的 guest 需要的，但它是新特性：[CNTP 隔离](2026-12-01-hv040-cntp-isolation-design.md) 明确写了不做，等第一个需要它的 guest。它要给 PPI 30 配一套与 PPI 27 相同的 Active、pending、屏蔽状态，要改 `vgic.c`、`vgic_v3_mmio.c`、`irq_handler.c` 和 `lifecycle_model_test.c`，比本片其余内容加起来还大，而且这些文件正由 lpimodel 修改。按任务要求停在这里。

本片的改动不会白做：将来投递时，换出的 vCPU 也要靠同一个 `hv_timer` 叫醒。

### 设计

`vtimer_wake_arm` 取两个定时器中较早的截止时间：

- CNTV：ENABLE=1、IMASK=0 时，`cntv_cval + cntvoff`，与现在相同。不看 PPI 27 的使能位，也与现在相同：PPI 27 关着时会早醒，架构允许；
- CNTP：ENABLE=1、IMASK=0，**而且 PPI 30 在本 vCPU 的 `GICR_ISENABLER0` 里已使能**时，`cntp_cval`。不加 `cntvoff`：CNTP 对着物理计数器；
- 都没有就 `hv_timer_del`，与现在相同。

```mermaid
sequenceDiagram
    participant G as guest vCPU
    participant W as handle_wfx / vcpu_arch_block
    participant T as vtimer_wake_arm
    participant Q as hv_timer
    G->>W: WFI 陷入（邻居在排队）
    W->>W: cntp_save，存 CNTV
    W->>T: BLOCK
    T->>Q: add(min(CNTV, CNTP))
    Q-->>G: 到期：sched_wake，入队，WFI 之后继续
```

**为什么要看 PPI 30 的使能位**：不看也能修好上表那一行，但引导程序若留下一个已到期、未屏蔽的 CNTP，后面的 Linux 每次 WFI 都会立刻被叫醒，空闲的 pCPU 又会空转。真机上 PPI 30 没使能就不会这样。现有 `xvm` 的 VM0 正是这种状态，看使能位时它不用改（O，`fix-xvm.log` ALL PASS）。

实现约束：

- 使能位在 `v->owner->arch.vgicr[v->vcpu_idx].isenabler0`，用 `__atomic_load_n(…, __ATOMIC_RELAXED)` 读，不拿锁：别的 vCPU 在 `vgic_lock` 下写整个字，读到的只会是写前或写后的值。写后有 `dmb ish`，所以邻居先使能、再用内存通知本 vCPU，本 vCPU 看到通知后再 WFI，就一定读到使能（R）。读到写前的值等于“睡下之后才使能”，见已知缺口 2。只读，不碰 vGIC 的文件。架构师在最终代码上复核（R）：u32 对齐读不会撕裂；本 vCPU 自己的写在同一 pCPU 上先陷入，必然看到；与别人的 `ICENABLER0` 竞争最多早醒一次，架构允许。对本片的承诺，relaxed 够用；修缺口 2 时不够，见该条。
- INTID 30 在 `vtimer.c` 里定义一个常量并写明来源，两块板相同。
- `vtimer.h` 和 `vtimer.c` 里“CNTV deadline”的注释一起改。`handle_wfx` 在 `vmexit.c` 的注释不改。
- CPU_SUSPEND 走同一个 `vcpu_arch_block`，一起修好。

**模式**：沿用 ADR-0041 的 Command（截止时间加回调），每个 vCPU 仍是一个定时器。放弃：给 CNTP 另设一个 `hv_timer`（多一套 add、del，没有好处）；在 `handle_wfx` 里改回 yield（CNTP 开着的空闲 vCPU 会空转，CPU_SUSPEND 也修不到）；清 EL1PCEN 改为陷入模拟（要新写模拟）。

## 2. FEAT_IDST（不改）

规则（R）：有 FEAT_IDST 的 CPU 上，读 ID 空间（op0=3，op1=0、1、3，CRn=0，CRm 0–7）里不可访问的寄存器，异常的 EC 是 0x18，ISS 是该指令的；向量不变，仍是同步异常那一个。`inject_undef`（`A/vmexit/vmexit.c:395`）总给 EC 0。

走不到（R）。它有三处调用：AArch32 陷入、隐藏特性的指令，都不是 ID 空间的 MRS；剩下 `handle_sysreg_trap` 的默认分支：

- op1=0：全部在前面的 TID3 分支模拟，不会 UNDEF；
- op1=1、3：不陷入。`HCR_EL2` 的 TID1、TID2 为 0（`HCR_EL2_GUEST_BASE == 0x807c2039`，有静态断言），TID4、TID5 没有代码置位，细粒度陷入全部写 0。由硬件直接给 guest 正确的综合征。

`gfuzz` 在 `-cpu max` 上已按 EC 0x18 逐字核对这一空间，[上一片](2026-12-28-arm-debug-trace-gaps.md) 的种子 1–3 通过。A72、A76、A55 都没有这个特性。为走不到的路径加代码无法用真实的陷入验证，所以不加。**重新看的条件不变**：打开 TID1、TID2、TID4 或 TID5，并让其中某个寄存器 UNDEF。

## 3. PA 上限（不改）

规则（R）：Stage-2 描述符的输出地址超过 `VTCR_EL2.PS`（和 CPU 的 PARange 中较小者）时，产生 Stage-2 地址大小错误，访问不发生。不是“由实现决定”。

| 对象 | 结果 | 证据 |
|---|---|---|
| QEMU，cortex-a72（PARange 44 位）、a76、a55；叶子的 PA 是 RAM 地址加 2^40、2^44 或 2^47 | `s2_map` 返回 0；guest 读它得到 Stage-2 fault，FSC 0x03（地址大小，第 3 级），EL2 注入同步外部 abort（ESR 0x96000010），目标寄存器不变，vCPU 继续跑。没有读到低 40 位相同的那页 RAM | O，`proto-a72.log`、`proto-a76.log`、`proto-a55.log`；ESR 和寄存器的值只有 a55 那次打印正确，a72、a76 只看 EL2 的 fault 行 |
| RK3588 的 A55、A76 | 应当相同。板上 VM 读到的 PARange 是 2，即 40 位，与 PS 相等（以前的板上日志 `ptspi/board/`） | I：没有上板试过越界映射 |
| SMMU，STE 的 S2PS 也是 40 位 | 应当报地址大小错误并终止这次 DMA | I |

没有人能送进这样的 PA（R）：

- `HC_VM_MEM_REGION`：PA 由调用方自己的 Stage-2 翻译得来，而且 GPA 必须在它的 RAM 里；静态 RAM 由 `ram_config_valid` 限制在 2^40 以内；
- 直通的 BAR 和平台设备：GPA = HPA，IPA 上限是 2^39；
- MSI 门铃和 io_req 页：板级常量和 EL2 镜像地址。

把 `S2_PA_LIMIT` 改成 2^40 只要一行，但试过之后 `stage2_model_test` 起不来（H）：它的 io_req 页用的是 host 进程的地址，高于 2^40，得连带改测试的内存布局。为一个走不到、而且硬件会挡住的情形不值得。**重新看的条件**：新增一个不经检查就把外来 PA 交给 `s2_map` 的调用方，或 PS 不再是 40 位。那时常量与 `VTCR_PS`、`STE2_S2PS_40` 一起改。

## 4. 链接的上下文断点（只补测试）

原型里地址断点 0 链接到 5 号断点（BT=3，值 0x1237）：`CONTEXTIDR_EL1` 为 0x1234、0x1236 时不命中，为 0x1237 时命中一次。cortex-a72、a76、a55 都通过（O，三份 `proto-*.log`；源码 `debug.c`）。三种 CPU 都是 6 个断点，其中 4、5 号能比较上下文。低两位非 0，所以能抓到“断点值又丢掉 [1:0]”。

不链接的上下文断点（BT=2）QEMU 不实现，仍没有端到端测试。

## 范围锁

改：`A/timer/vtimer.c`、`A/timer/vtimer.h`（注释）；新增 `tests/host/vtimer_wake_test.c`；`tests/svm/cases/preempt.c`、`debug.c` 和两份 expect；`Makefile`（新 host 测试接入 `host-test`）。

不改：`vgic*.c`、`vgic_its.c`、`irq_handler.c`、`vmexit.c`、`vm.c`、`lifecycle_model_test.c`、`s2_table.c`。没有新 hypercall、ABI 或特性。过程中新发现的问题只记缺口。

**与 lpimodel 的叠放**：两边只共有 `Makefile`，改的地方不同。先后都可以；建议本片在后。`lifecycle_model_test` 链接了 `vtimer.c`，但它的 guest 不写 CNTP，影子一直是 0，行为不变（H：带原型修复跑默认种子 1–40，PASS）。

## RED 要写的用例

| 号 | 用例 | 通过 | 基线 | 怎样会假通过，怎样排除 |
|---|---|---|---|---|
| A1 | host，新 `vtimer_wake_test`：链接产品的 `vtimer.c`，`hv_timer_add`、`del` 用桩记录。CNTV_CTL 与 CNTP_CTL 各 8 种、PPI 30 使能与否、两个 CVAL 各取 0/100/200、`cntvoff`=7，共 1152 种 | 醒来的时刻等于参考值，每次恰好一次 add 或 del | **失败** 128 种（`red/a1-base.log`；原型比较截止时间的数值，算成 132，多出的 4 种两边都已到期，醒来的时刻相同） | 参考值照抄产品：直接写规则，不引用产品常量。用错 vCPU 的使能位：邻居 vCPU 的帧设成相反值 |
| A2 | QEMU `preempt` 末尾加一段：vCPU1 在忙（现成），vCPU0 关掉 CNTV、屏蔽 IRQ、使能 PPI 30（Group 1），CNTP 设在 20 ms 后，循环 WFI 直到 ISTATUS=1 | 打印新标记，场景结束 | **失败**：挂住，10 s 超时，没有新标记和 DONE | WFI 没有睡：循环次数须 ≤ 10，返回时 `CNTPCT` ≥ 截止时间。次数少不证明 vCPU0 让出过 pCPU：另查等待期间 vCPU1 的计数变了。挂住时由 vCPU1 在到期 1 s 后报 FAIL |
| A3 | QEMU `debug` 加第 4 节那一段，放在单步检查之前，用完清掉 5 号断点和 `CONTEXTIDR_EL1` | 两个新标记 | 通过：产品是对的，靠变异 M9 证明有效 | 断点根本没命中：先不命中，再命中恰好一次。启动时核对 `ID_AA64DFR0_EL1` 的 BRPs=5、CTX_CMPs=1 |

A1、A2 在基线上必须失败。原型 `proto-vtimer_wake_test.c`、`cntp.c`、`debug.c` 可以参考，不要原样提交；修复原型是 `proto-fix.diff`。测试是一个提交，放在修复之后，保证每个提交单独都能过 host-test。

## 变异

M1–M8 已在原型上跑过，A1 全部抓到（`host-wake.log`）；在最终代码上连同 RED 另加的 7 个重跑，全部抓到（`green/a1-mutants.log`）：

| 变异 | 抓到它的 |
|---|---|
| M1 不看 PPI 30 使能位 | A1 |
| M2 取较晚的截止时间 | A1 |
| M3 总用 CNTP | A1 |
| M4 不看 IMASK | A1 |
| M5 看 PPI 27 的使能位 | A1 |
| M6 看 vCPU0 的帧 | A1 |
| M7 CNTP 也加 `cntvoff` | A1 |
| M8 都没有时不 `del` | A1 |
| M9 `vdebug.c` 的断点值再去掉 [1:0] | A3（`red/d-run.log`），`vdebug_test`（`red/vdebug-mutants.log`） |
| M10 `vtimer_wake_arm` 恢复基线 | A1，A2 |

## 门禁

1. `make host-test`；每个提交单独构建（qemu_virt、rk3588、x86 stub）0 警告；`check-arch-boundary`。
2. D：`make test`（含 `preempt`、`debug`、`xvm`）；`make test-linux`，空闲 WFX 检查仍是 0。
3. `lifecycle_model_test` 长跑：100 个种子各 100 万步，确认没有回归。
4. RK3588：与同批切片共用一次上板。桩场景不在板上跑，所以板上**只证明没有回归**：

| 板上能说明 | 板上不能说明 |
|---|---|
| 两个 Linux VM 到 shell；CNTV 的阻塞和唤醒在 A55、A76 上仍正常，Linux 每次空闲都走改过的 `vtimer_wake_arm` | CNTP 到期结束 WFI：Linux 不设 CNTP，新分支不会取到。只有 QEMU 和 host 测试证明 |
| 空闲时 WFX 计数不涨：没有多余的唤醒 | 两个 CNTP 等待者互换的开销（已知缺口 1），PPI 30 的投递 |
| | 链接的上下文断点；PA 超过 40 位时的 fault（第 3 节，仍是推断） |

## 实现与核对

提交：`770149b6`（修复）、`36e821d2`（测试），叠在 `cfafb25c` 上。

| 调用路径（R） | 结果 |
|---|---|
| 陷入的 WFI、CPU_SUSPEND | 都经 `vcpu_arch_block`，先 `cntp_save` 再 `vtimer_wake_arm`，读到的是刚存下的值。`vtimer_wake_arm` 没有别的调用方 |
| 暂停 | BLOCKED 的 vCPU 到期仍变成 RUNNABLE，取队时因为 VM 暂停被丢下，恢复时重新入队；与 CNTV 相同 |
| 重置、销毁 | 仍先 `vtimer_wake_del`；CNTP 影子清 0，不会用上一个 guest 的截止时间 |
| 换了 pCPU 的 vCPU | `hv_timer_add` 先从旧队列摘下，再加到本 pCPU |
| 实时 vCPU | WFI 陷入或 CPU_SUSPEND 时同样装定时器；不陷入的见已知缺口 3 |

| 验证 | 结果 |
|---|---|
| 变异 | A1 抓到全部 16 个（`green/a1-mutants.log`） |
| 每个提交：6 种构建、host-test、`check-arch-boundary` | 全部 rc=0，0 警告（`green/builds.sum`） |
| `lifecycle_model_test`，100 个种子各 100 万步 | PASS（`green/lifecycle100.log`）；模型的 guest 不写 CNTP，只证明没有回归 |
| D：`test-qemu-preempt` 10 次，`test-qemu-debug` | 10 次都 PASS；PASS（`green/gate-short.log`）。QEMU 变异：恢复基线的 `vtimer.c` 时 `preempt` 失败，M9 和另外 3 个断点变异时 `debug` 失败（`green/mut-qemu.log`） |
| D：`make test`，`make test-linux` | PASS，988 s；PASS，425 s，两个 Linux VM 空闲时每秒 WFI 退出为 0（`green/gate-*.log`） |
| 独立审查（`review.md`，R2） | PASS，没有 blocking、major；4 条 minor，都不改代码，裁定见下 |
| 共用门禁，head `36e821d2`（`stack15/gate/`） | PASS：D 上 23 个任务第一次跑都 rc=0：`preempt` 10 次（与 soak 同时跑）、`make test`、`test-linux` 3 次（空闲 WFI 退出都是每秒 0）、soak 1819 s、x86 svm 和 vmx、OP-TEE `tee` 和 `dm_tee`。A1 在基线的 `vtimer.c` 上 128 种失败，在 head 上 0 |
| RK3588，一次上电（`stack15/board/`） | PASS：驱动 rc=0，VM0、VM1 到 shell，VM2 反复启动和重启正常；空闲 3 s 内 VM0、VM1 四个 vCPU 的 WFX 计数都没有变。之后恢复正常启动，板上文件与之前相同。只证明没有回归，范围见“门禁”第 4 条 |
| 关卡②裁定（架构师） | **PASS**。没有测的：host 停住超过 1 s（已知缺口 8），两个 CNTP 等待者互换的开销（已知缺口 1） |

审查的 4 条 minor：

| 发现 | 裁定 |
|---|---|
| 两个 CNTP 等待者会不停互换 | 写进已知缺口 1 |
| `preempt.c:205` 可能误报 FAIL | 接受，已知缺口 8 |
| `vmexit.c:173-175` 的注释只提 CNTV | 本片不碰该文件，已知缺口 9 |
| A1 的 CVAL 没有接近 ~0 的值 | 不补。审查另跑边界（`review-edge.c`，H）：`cntvoff`=0 时 5408 种 0 错；`cntvoff`=7 时 300 种早醒，全来自 CNTV 的进位，基线就有，`vtimer.c` 的 `ponytail:` 注释写明了，今天 `cntvoff` 都是 0 |

## 已知缺口

1. **PPI 30 不投递**（2026-12-30 起只剩非实时 VM，见 [realtime-cntp-wake](2026-12-30-realtime-cntp-wake.md)）。等 CNTP 中断的 guest 永远收不到，独占时也一样；本片之后，它的 WFI 在共用 pCPU 时会在到期后不断返回，占用自己的时间片，不再一直睡着。两个 vCPU 共用 pCPU、各有一个已到期的 CNTP（未屏蔽，PPI 30 已使能）、都循环 WFI 时，会不停互换，pCPU 不再空闲；以前两个都一直睡。第三个 vCPU 仍得到自己的份额（审查，R/I，没有实测）。触发条件：第一个要用 CNTP 中断的 guest。
2. （2026-12-29 已修，见 [irq-steal](2026-12-29-irq-steal.md)）vCPU 睡下**之后**，别的 vCPU 才替它使能 PPI 30：不会补装唤醒定时器，CNTP 叫不醒它，只有别的唤醒源（CNTV 截止时间、SGI、SPI、LPI）能。要修得改 `vgic_v3_mmio.c`，等 lpimodel 合入之后：`ISENABLER0` 写到第 30 位时叫醒 BLOCKED 的目标，它再 WFI 就会重新装定时器。写方已是“存、`dmb ish`、再看”；睡下的一方也要在发布 BLOCKED 之后、读 `isenabler0` 之前加全屏障，否则两边可能互相看不到（R）。`vtimer.c` 里有 `ponytail:` 注释。触发条件：第一个这样做的 guest；GICR 一般由本 vCPU 自己写。
3. （2026-12-30 已修，见 [realtime-cntp-wake](2026-12-30-realtime-cntp-wake.md)：PPI 30 投递给实时 VM）独占且没有时间片的实时 vCPU，WFI 在硬件上睡，物理 PPI 30 没使能，CNTP 叫不醒它。
4. 只轮询内存、没有任何唤醒事件的 WFI 仍可能一直睡：架构允许。
5. FEAT_IDST，见第 2 节。
6. 不链接的上下文断点没有端到端测试；RK3588 上的上下文断点也没有。
7. EL2 的 fault 日志把地址大小错误写成 `class=unknown`、`ipa_valid=0`；处理是对的，只是日志。
8. `preempt` 的 CNTP 一段可能误报 FAIL：QEMU 的 pCPU 线程在 vCPU0 等待时被 host 停住超过 1 s，恢复后 vCPU1 若先跑，就报 “sleeps on”（审查，R/I，没有复现；D 上作者和共用门禁各 10 次都通过，没有强制制造停顿）。触发条件：真出现一次时，改为数 vCPU1 在到期后见到的时间片，不只看墙钟。
9. （2026-12-29 已订正，见 [irq-steal](2026-12-29-irq-steal.md)）`vmexit.c:173-175` 的注释只说 CNTV 截止时间会叫醒，漏了 CNTP。lpimodel 合入后订正，只改注释。

## 合入时要改的文档

`docs/reference/` 下：

- `arm/current-architecture.md:311`：2026-12-28 那条关于轮询 CNTP 的说明，加带日期的订正；
- `arch-hook-contract.md:63` 和 `:126`：`vcpu_arch_block` 的唤醒源加上 CNTP。

其他：

- `docs/adr/0041-generic-hv-timer-deadline-queue.md` 规则 5：加带日期的补充；
- 来源 spec 的缺口各加一句指向本文：wfx-exit-jump 缺口 5、arm-debug-trace-gaps 的两条、stage2-model 缺口 3、arm-wfi-block 与 CNTP 隔离里“CNTP 不作为唤醒源”。
