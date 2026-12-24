# ARM：共享 pCPU 上 guest 的 set/way 清理分段完成

> 日期：2026-12-24。关联：HV-1（CPU 虚拟化与 VM 管理）。设计见 [spec](../superpowers/specs/2026-12-24-arm-setway-preempt.md)；
> 调查与 RED 见 `hv-artifacts/rk3588-gates/swcl/red/scope.md`。fix `31496a63`，test `eac53e52`，基于 develop `df2c6123`。
> 来源：[set/way 陷入报告](2026-12-09-arm-setway-trap.md)的已知缺口「陷入的 pCPU 不让出」，以及 `stage2_clean_ram` 里的 `ponytail:` 注释。

## 问题

guest 执行 DC ISW/CSW/CISW，或者开关缓存（写 SCTLR_EL1），EL2 就要把这个 VM 的全部 RAM 按 VA 清到 PoC（[set/way 陷入报告](2026-12-09-arm-setway-trap.md)）。以前这件事在一次陷入里做完：

- 整次清理期间 EL2 的物理中断一直屏蔽。异常进入时 DAIF 被屏蔽，`handle_sysreg_trap → setway_apply → stage2_clean_ram` 全程不开中断；EL2 只在 `sched_loop` 的空闲窗口里开中断。
- 所以这个 pCPU 上的 10 ms tick、别的 pCPU 发来的 kick（包括 pause 的确认）、邻居 vCPU 的 vtimer、EL2 shell 的串口输入，都要等到清理结束、eret 回 guest 时才处理。
- 别的 pCPU 等它的也被拖住：pause 确认、restart 的确认、stop 后的退出，都要等整次清理做完。
- stage-2 表锁每 2 MB 放一次（2026-12-09 已经这样），所以别的 pCPU 上的 MSI 注入和 DM 内存操作最多等一个 2 MB 块，不受这次问题影响。

D 上实测（develop `df2c6123`，QEMU TCG，cortex-a72；用临时计时补丁，见 `red/logs/swm-*.log`）：

| 清理方 RAM | 一次清理 | 同 pCPU 邻居的最长间隔 | guest 无限重复时邻居的份额（公平值 50%） |
|---|---|---|---|
| 256 MB（Linux VM1） | 42.6–43.9 ms | 45–46 ms | 470 / 2500 ms = **18.8%** |
| 768 MB（Service VM 自己的 RAM，RED 场景） | ≈ 131 ms | **131 ms** | 未测 |
| 1 GB（Service VM 映射的全部 RAM） | 171.0–174.1 ms | 175 ms | 138 / 2500 ms = **5.5%** |
| 1016 MB（GREEN 之后的门禁场景） | — | 173 ms（`green2/develop-share.log`） | 149 / 2000 ms = 7.5%（`green2/develop-share-inf.log`） |

- 规律：邻居最长间隔 ≈ 一次清理的时长；重复时邻居份额 ≈ 10 ms ÷（10 ms + 清理时长）。
- `stage2.c` 注释里的「TCG 上约 1 s / 256 MB」是错的，实测是 43 ms，偏高约 23 倍。
- FWB 救不了：有 FEAT_S2FWB 时清理直接返回，但 QEMU 的 cortex-a72/a55/a76 和 RK3588 的 A55/A76 都没有 FWB（S2FWB 是 Armv8.4，A55/A76 是 v8.2）。只有 `-cpu max` 的 fwb 场景有。

**guest 能多频繁地触发**：不受“每次翻转缓存一次”的限制。缓存开着时循环执行 `dc cisw`（TVM 关：清理并打开 TVM）和一次不改值的 `msr sctlr_el1`（TVM 开着所以陷入；on→on 不清理，关 TVM），每 2 次陷入就是一次整 VM 清理。RED 场景用的就是这个循环。

## 谁会触发

**不是 Linux。** Linux arm64 内核不用 set/way；EL0 执行 DC ISW 会 UNDEF，不会陷入 EL2。现有 Linux 门禁里从来没出现过 `cleaned ... KB` 这一行。

会触发的是 guest 的内核或固件：U-Boot、EDK2、裸机程序，以及恶意内核。受害的是和它共用 pCPU 的普通 VM，例如 Linux profile 里共用 pCPU0/1 的 Service VM 和 VM1。实时 VM 独占自己的 pCPU（`vm_rt_pcpu_shared`），不会和清理方共用，只会碰到跨 pCPU 的表锁，最多等一个 2 MB 块。

## 现在的做法

- **每次陷入最多清 2 MB 的 RAM**（`stage2_clean_ram(m, ipa, &done)`，返回下一段的 IPA，清完返回 0；空洞跳过，不算一段）。
- 没清完就**不跳过那条指令**，直接回 guest。guest 再次执行同一条指令，再次陷入，从 vCPU 里的游标接着清（`struct setway_clean`，在 `<arch/setway.h>`，挂在 `vcpu_arch.sw`）。游标记着指令地址 `pc`、下一段的 `ipa`、已清的字节数 `done`、第一次陷入时的决定 `act`。
- 两段之间这个 vCPU 就是一个普通的“在 guest 里”的 vCPU：eret 时挂着的 tick 或 kick 立刻以 IRQ 进入 EL2（HCR_EL2.IMO），抢占、pause 的确认、stop 都照常工作。只有一点不同：它的虚拟 CPU 接口不送中断（见下）。
- **SCTLR_EL1 的写和 TVM 的变化在清完之后才生效**，`cleaned N KB` 每次清理只打印一行（N 是总量）。在这之前那条 MSR 在架构上还没执行：guest 本来就运行在旧的 SCTLR 下。有 FWB 时第一段就完成。
- **游标作废**：CPU_ON（`vpsci.c`）、`vcpu_arch_reset`（VM 创建和重启都调用它）、`vcpu_arch_destroy` 都把它清零，下一次加载由 `vgic_init` 重新打开中断送达；pause 保留它，resume 后同一条指令接着清。
- 每段都在表锁下从游标重新走页表，不缓存 PA：清理途中 remap 了也不会用到陈旧的地址。
- guest 清自己的内存花的时间算它自己的时间片，不另设限额。

### 为什么回到 guest，而不是在 EL2 里让出

EL2 每个 pCPU 只有一个栈，没法挂起一段 EL2 调用链：

- 切换走的唯一途径是 `hv_restore`，它 longjmp 回 run loop，丢掉 C 栈；被抢占的 vCPU 回来时，`vcpu_arch_run` 只按保存的 guest 寄存器重新进入 guest。
- 如果在清理循环里开 IRQ 让 tick 进来：当前 EL 的 IRQ 向量只为空闲窗口设计；tick 的处理函数会直接 `hv_restore`，可能正好持有 stage-2 表锁，于是死锁；而且被丢掉的 handler 栈里还有游标以外的状态。
- 所以“在 EL2 里让出”只能做成“放弃这次 handler，不前进 ELR，下次从游标继续”，也就是现在的做法。

KVM 也是分块：`stage2_flush_vm` 经 `stage2_apply_range_resched` 按块清，块之间 `cond_resched_rwlock_write` 放锁并可以调度。区别是 KVM 的 vCPU 线程是可抢占的 host 线程；我们没有 host 内核，唯一的抢占点是回到 guest，所以分块的边界放在陷入的返回上。

### 为什么两段之间不给 guest 送中断

只分段还不够。两段之间 guest 回到了 EL1，如果它的中断处理程序在这时运行，清理对 guest 就不再是一条指令：

- **已清的行可能又被弄脏**：处理程序写了已经清过的那部分 RAM，随后 guest 关缓存，就会从内存读到旧数据。
- **处理程序可能切换到别的上下文**：被打断的那条指令再也不回来，而另一个上下文在同一地址执行同一条指令时，会接着别人的游标做，只清了后半段。

GREEN 的第一版在返回 guest 时屏蔽它保存的 PSTATE.A/I/F，原值存在游标里，下一次同步退出再恢复。审查发现它会泄漏：guest 可以在那条指令上直接进入自己的 EL1 异常（Stage-1 取指 abort、硬件断点），这时屏蔽后的值进了 SPSR_EL1，EL2 看不到也改不回来；修补它要跟踪“屏蔽时的地址”和原值，处理程序嵌套时还剩两个已知限制。

现在的做法不碰 guest 的 PSTATE，也不保存任何东西：

- 清理没完成时，返回 guest 之前关掉这个 vCPU 的虚拟 CPU 接口（`vgic_deliver(v, false)`，`ICH_HCR_EL2.En = 0`）。所有写 ICH_HCR_EL2 的地方都抄 vCPU 的影子值，所以它在切换前后都保持关着。En 清零时中断留在列表寄存器和 pending 集合里，IAR 读到 spurious，也不产生维护中断。hypervisor 只经列表寄存器注入 vIRQ / vFIQ，不用 HCR_EL2.VI/VF/VSE，所以这就够了。
- guest 的任何一次退出，只要 PC 不是那条指令，不论同步还是 IRQ 退出，都让清理作废并重新打开送达（`setway_void`：同步退出在 `handle_exit` 开头，IRQ 退出在 `irq_handler_asm.S` 调 `el2_irq_handler` 之前的 `handle_irq_exit`）。那条指令如果再陷入，就从头清：清理只可能重复，不会被截短。
- 在那条指令上的 IRQ 退出（tick、kick）不作废：vCPU 被抢占、换回来以后，接着执行那条指令。
- 清完的那一段打开送达（`vgic_deliver(v, true)`），挂着的 guest 中断这时才进来，落在 dc 之后。

```mermaid
sequenceDiagram
    participant G0 as VM0 vCPU0（清理方）
    participant EL2 as EL2（pCPU0）
    participant G1 as VM1 vCPU1（邻居，同 pCPU0）

    G0->>EL2: dc cisw 陷入（EC 0x18）
    EL2->>EL2: setway_void：没有未完成的清理
    EL2->>EL2: setway_begin：新的清理，游标 ipa=0
    EL2->>EL2: stage2_clean_ram：清 2 MB
    EL2->>EL2: vgic_deliver(off)：ICH_HCR_EL2.En = 0，不跳过指令
    EL2-->>G0: eret 回同一条 dc
    Note over EL2: 挂着的 tick 以 IRQ 进入 EL2（PC 仍是 dc，不作废）
    EL2->>G1: 时间片到，切到邻居
    G1-->>EL2: 跑满 10 ms，tick
    EL2-->>G0: 切回清理方，En 仍为 0，还在那条 dc
    G0->>EL2: 同一条 dc 再次陷入
    EL2->>EL2: setway_begin：接着游标，用第一次的决定
    EL2->>EL2: ……直到 stage2_clean_ram 返回 0
    EL2->>EL2: setway_advance 完成，vgic_deliver(on)，打印 cleaned N KB，改 TVM
    EL2-->>G0: guest_skip_insn，回到 dc 之后；挂着的 vIRQ 这时送达
```

## 修复前后

D 上，门禁场景 `setway_share`（svm_xvm profile，VM0 1016 MB，VM0 vCPU0 与 VM1 vCPU1 共用 pCPU0）：

| 项目 | 修复前（develop） | 修复后 |
|---|---|---|
| 清 3 次时邻居的最长间隔 | 173 ms（`green2/develop-share.log`） | 10 ms，正好一个时间片（`green3/share-1..3.log`，3 次） |
| 清 3 次时邻居在 2000 ms 窗口里跑到的时间 | 1439 ms | 1423–1431 ms |
| guest 无限重复时邻居的份额 | 149 / 2000 ms = 7.5% | 989 / 2000 ms = 49.5%（`green3/share-inf.log`），最长间隔 10 ms |
| 一次清理里 EL2 的中断 | 全程屏蔽 | 每 2 MB 返回一次 guest，中间照常处理 |
| guest 看到的 | 一条指令 | 仍是一条指令：两段之间它的中断不送达 |
| 每次清理的陷入次数（计数与 trace） | 1 次 | 每 2 MB 一次 |

- 邻居在 3 次清理里跑到的总时间差不多，因为清理方自己的时间片照样用来清理；变化在于邻居不再一次等 173 ms。
- 两个 `*-inf` 都用 `CLEANS` 无限大的临时构建，场景不会正常结束，rc=2 是预期的；只看邻居的计数。

**板上没有测修复前的 develop。** 板上一次 768 MB 的清理是 39.9 ms（见「门禁」），所以 develop 在真机上一次清理大约让邻居等 40 ms，比 TCG 上的影响小；但 guest 反复清理时，邻居照样会被饿着，份额约 10 ÷（10 + 40）= 20%（按上面的规律推算，没有实测）。

## 测试（`eac53e52`）

- **QEMU 场景 `test-qemu-setway-share`**（新，加入 `make test` 聚合；聚合里的 QEMU 目标从 50 个变成 51 个）：
  - `tests/svm/cases/setway_share.c` 与 `expect/setway_share.txt`，用 svm_xvm profile，新的 `SVM_MEM_SIZE`（→ `CONFIG_SVM_MEM_SIZE`，`vm_configs.c`）把 VM0 设为 1016 MB（`0x3F800000`）。
  - VM0 打开 MMU 和缓存，清 3 次；VM1 在 2 s 窗口里自旋读虚拟计数器，最长间隔必须小于 60 ms；hypervisor 必须恰好打出 3 行 `VM0 vcpu0: set/way: cleaned 10403xx KB to PoC`。60 ms 给 host 卡顿留了约 50 ms 的余量；develop 上是 173 ms。
  - VM0 先给第一次清理计时；之后的清理里把 vtimer 定在半个清理时长之后到期，IRQ 开着，直到有一次能说明问题：IRQ 必须落在 dc 之后（`SWSHARE0: vtimer IRQ after the clean`），不能落在两段之间（`CHECK FAILED vtimer IRQ inside the clean`）。定时器在 dc 之前就到期（dc 前读 ISTATUS）或者在清理结束后才到期的那一次不算数，所以 host 卡顿造不出假的泄漏。
- **host 测试**（`tests/host/setway_test.c`，include 改为 `<arch/setway.h>`，setway 65 条断言）：
  - 分段清理的续做：同一条指令再次陷入，从上一段结束处接着，用第一次陷入的决定；到达末尾的那一段完成它；中间换了别的指令或 vCPU 被复位，就从头开始。
  - 哪些退出让未完成的清理作废、重新打开送达：来自别的 PC 的任何退出，且只作废一次；来自那条指令本身的不作废。在那里进入的异常的处理程序在它第一次退出时作废清理；处理程序自己的 set/way 清理同样被保留，回到原指令时又作废它。
- **反向验证**（D 上，临时改动，没有提交）：`green3/nohold-share.log` 是每一段之后都不关送达的变体。3 次清理照样完成、邻居间隔 10 ms，但场景打出 `SWSHARE0: CHECK FAILED vtimer IRQ inside the clean`，门禁失败。所以 vtimer 这一项能抓住“两段之间送了中断”。
- `tests/integration/run_linux_xvm_test.py`：`od_bytes` 多了 3 个自检（完整行后有杂字、完整行之前先出现切在半个字节处的碎片、字节比要求的多）。它们在 develop 上本来就通过，是覆盖补全。
- `vcpu.state` 和 `vcpu.launched` 的偏移后移 0x20（`check_offsets_target.c`）；没有汇编读它们。

## 门禁

`gate/sum` 和 `board/sum` 的第 2 轮跑在 fix `e0f05444`、test `7f702feb` 上；合入用的 `31496a63` / `eac53e52` 编出的二进制与它们逐字节相同（`green4/bins-*.txt`：arm、rksmmu、svm、vmx 的 sha256 一致）。

### D 上的 QEMU

| 项目 | 次数 | 结果 |
|---|---|---|
| `make test` | 2 | 都是 rc=0（711 s、899 s），57 个 `ALL PASS`，失败行与之前各片同形（pause_fault 的预期反例）。`setway_share` PASS，3 行 `cleaned 1040392 KB`；第二次保留了 guest 原始日志：邻居最长间隔 10 ms，2000 ms 里跑了 1416 ms，vtimer IRQ 落在清理之后 |
| `make test-linux` | 2 | `Linux XVM PASS`，rc=0（341 s、336 s） |
| `make test-soak` | 1 | rc=0，1816 s |
| OP-TEE `dm_tee` | 1 | rc=0 |
| 探针：Linux 门禁里让 VM0 的一个内核模块循环做整 VM 清理（`probe.diff`，不入库） | 1 | rc=0。同 pCPU 的 VM1 vCPU1 单独跑时最长间隔 386 µs、3000 ms 里跑 2999 ms；VM0 清理时 11063 µs、1453 ms；36 次清理都是整 VM（1048588 KB），两个 VM 的 arch_timer 计数都在增长 |
| 探针：实时 VM2 循环清理（每秒约 43 次）时 pause 与 destroy | 1 | pause rc=0（guest 内 0.01 / 0.02 s，往返 0.118 / 0.125 s），destroy rc=0（0.09 / 0.08 s），之后 VM0、VM1 都在 |
| `make host-test` 与静态检查 | 1 | rc=0；setway 65 条断言；check-arch-boundary、check-offsets（含 target） |
| x86 | — | 没有在 D 上跑：与 develop `df2c6123` 相比 30 个 `.bin` 和 svm_x86 / _pt / _wx 的 ELF 逐字节相同；linux 的 ELF 去掉调试信息和 `.comment` 后相同 |

### RK3588

2 次上电。

| 项目 | 提交 | 结果 |
|---|---|---|
| 测量：裸机 `setway_share`，VM0 768 MB（加 `board-measure.diff` 计时） | `0daec7c1`（分段方式此后没变） | 3 次清理，每次 786440 KB，**39.9 ms，386 段，最长一段 104–105 µs**；邻居最长间隔 10 ms，2000 ms 里跑了 1837 ms；vtimer IRQ 落在清理之后 |
| Linux 回归，外加 VM0 循环清理（`hv-boot-linux.py` 加 SWB 一步，linux_smmu，hypervisor `150969b4`） | `7f702feb` | rc=0，所有标记都出现（VM2、回收、PMU、SWB、外部 abort）。VM0 vCPU1 用内核模块循环做整 VM 清理，同在 pCPU1 的 VM1 vCPU1 测 3 s：单独时最长间隔 21 µs、跑 2999 ms；VM0 清理时 **10152 µs、1494 / 3000 ms**。记下的 64 次清理都是整 VM（1048588 KB），共清 200 次；VM0 两个 CPU 的 arch_timer 计数照常增长，VM1 的 eth0（r8169，MSI-X 经 ITS）中断 7→10、tx 3→6，链路仍 up。没有 IOMMU、SError、卡住或停 vCPU 的行 |

- 第 1 轮测量后 fix 改了（PSTATE 屏蔽换成关送达），分段本身没变，所以测量数字仍然有效；Linux 回归只在第 2 轮的代码上跑。
- 清理只写 VM0 自己的 RAM 和 VM0 自己的 EL1 / vCPU 状态（`dc civac` 是清加无效，不丢数据），所以在板上跑是安全的。A55/A76 没有 FWB，清理路径是真的。

## 已知缺口

- **在那条指令上进入、不经过任何退出就返回的 EL1 异常**：guest 在被保留的 PC 上进入自己的 EL1 异常（Stage-1 abort、断点），处理程序没有任何退出就返回，清理会从游标接着做，漏掉处理程序在游标之后弄脏的行。该处理程序在它下一次退出之前收不到中断；这段延迟由 10 ms tick 封顶，但实时 vCPU 没有 tick，不封顶。代码里 `setway_void` 上方的 `shortcut:` 注释写明了这一点，以及触发重新设计的条件（出现调试或重映射自己 set/way 代码的 guest 时，比较保留时存下的 ELR_EL1）。
- **IRQ 退出这条钩子没有场景测试**：`handle_irq_exit` 只靠 `setway_void` 的 host 用例覆盖。
- **x86 的 WBINVD 没有对应处理**：只记录现状，本片不做。
- **真机上清理对缓存的效果仍未直接验证**：QEMU 不模拟缓存；板上量的是时间，不是脏行有没有写到 PoC。
- **板上没有测修复前的 develop**：40 ms 和约 20% 的份额是推算。
- **每段 2 MB 是固定的**：板上最长一段约 105 µs，TCG 上约 0.3 ms，都远小于时间片；没有按测得的时长调整。
- **陷入计数和 trace 变多**：一次 1016 MB 的清理约 509 次系统寄存器退出（每 2 MB 一次）；板上 VM0 vCPU1 循环 200 次后 SYS 计数是 626131。看计数时要记住这一点。
