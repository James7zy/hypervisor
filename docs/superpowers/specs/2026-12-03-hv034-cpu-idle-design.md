# HV-034：CPU idle 与频率管理（ARM 部分）

**状态**：已完成（2026-12-03）。关卡① 与关卡② 均由架构师批准。
**Linear**：H-185（HV-Extended，原标“待确认”）。**架构覆盖**：ARM。AMD/Intel 见“不做”。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。

## “待确认”的结论：RK3588 调频走 SCMI

核对的是主线 Linux 6.12 的 `arch/arm64/boot/dts/rockchip/rk3588-base.dtsi`：

| 项 | 事实 |
|---|---|
| 调频 | 走 SCMI，不走 CRU：`scmi { compatible = "arm,scmi-smc"; arm,smc-id = <0x82000010>; shmem = <&scmi_shmem>; }`。时钟协议是 `protocol@14`，共享内存在 `0x10f000`。每个 CPU 都写了 `clocks = <&scmi_clk SCMI_CLK_CPUL/CPUB01/CPUB23>`。 |
| idle | 走 PSCI：`idle-states { entry-method = "psci"; }`，`CPU_SLEEP` 的 `arm,psci-suspend-param = <0x0010000>`（power-down 类型） |

所以 P-State 的拦截点是 guest 的 SMC 0x82000010，加上它写进共享内存的 SCMI 消息。这一步依赖 HV-010（SMC 路由）和真板：QEMU virt 没有 SCMI，门禁无法验证。

## 本票做：idle 直通（C-State 的 WFI 部分）

ACRN 的做法是：guest 的 idle 不拦截，只有共享 pCPU 时才把它变成调度点。

**现状**：`HCR_EL2.TWI` 一直置位，guest 每次执行 WFI 都陷入 EL2。`handle_wfx` 分三种情况：有虚拟中断待处理时直接回到 guest；队列里有别的 vCPU 时让出 pCPU；只有自己时 BLOCK，然后 EL2 自己 wfi，直到被中断唤醒。只有自己时的这一路，等于在 EL2 再做一次 guest 本来就会做的 wfi，多出两次陷入。

**决定**：TWI 按每次进入 guest 时的情况决定，与 KVM 的 `kvm_vcpu_load` 里根据 `single_task_running()` 开关 WFx 陷入是同一个思路。

1. **每次进入 guest**：`vcpu_arch_run` 改成一个 C 包装，原来的汇编改名为 `vcpu_arch_run_asm`。包装里看本 pCPU 的队列：
   - 队列空，说明 vCPU 独占这个 pCPU：清 TWI，guest 的 WFI 直接在硬件上睡；
     （2026-12-26 补：现在还要求调度循环自己也没事可做（`sched_idle_may_sleep`：没有欠着的暂停或重启）。否则空闲 guest 占着 pCPU，重启写回只能每个时间片做 2 ms，见 [空闲的邻居](2026-12-26-reboot-scrub-idle-neighbour.md)。）
   - 队列不空：置 TWI，WFI 仍是让出点。
2. **运行中来了新的可运行 vCPU**：只要有 vCPU 入队，都会 `cpu_arch_kick` 它所在的 pCPU。kick 的处理分支里，如果队列不空而当前 vCPU 的 TWI 是清的，就把 TWI 置上，并直接写到当前的 `HCR_EL2`。kick 让 guest 的 WFI 结束，guest 下次执行 WFI 时就会陷入并让出 pCPU，不必等这个时间片用完。
3. **唤醒源不变**：guest 在硬件 WFI 里睡着时，下面这些都会把它叫醒：
   - 物理中断：vtimer、直通 SPI、kick SGI，经 IMO 进 EL2；
   - 已经在 LR 里的虚拟中断。

   所以暂停、停机、注入这些路径照常工作。它们本来就会 kick 一个处于 RUNNING 的 vCPU。

`HCR_EL2_GUEST_BASE` 保持带 TWI，默认仍然陷入，只是动态清掉。

**`handle_wfx` 的 BLOCK 分支从此走不到**（关卡② 审查指出）：TWI 只在队列不空时置位，而能把队列取空的只有本 pCPU 自己的调度点，所以陷入的 WFI 只会落到前两种情况。代码保留，注释写明：将来如果有路径在 vCPU 运行时把队列取空，它仍是正确的处理。guest 要在 hypervisor 里阻塞（让出 pCPU 并靠唤醒路径回来），从此只有 PSCI CPU_SUSPEND 这一条路，它走的是同一套 `vcpu_arch_block` 和唤醒逻辑。

**对既有门禁的影响**：四个 SVM 场景原先用“独占 pCPU 时的 WFI”来测试 BLOCK 路径，现在这条 WFI 不再陷入，测的东西变了：

| 场景 | 原先测的 | 改法 |
|---|---|---|
| `xvm2` 的 VM0 vCPU1 | 共享 pCPU 的另一个 VM 被扫掉后，BLOCKED 的 vCPU 靠后台定时器被唤醒 | 改用 CPU_SUSPEND，循环到自己的 tick 计数变化为止 |
| `psci` 的 vCPU1 | SGI 唤醒 BLOCKED 的 vCPU | 改用 CPU_SUSPEND |
| `pause-timer` 的目标 vCPU | 暂停时，timer 唤醒不能绕过入口闸门 | 两次 tick 之间改用 CPU_SUSPEND |
| `traps` | “TWI 陷入的 wfi 会阻塞并被唤醒” | 保留 WFI，期望行改成 `wfi slept and woke (idle passthrough)`：它现在测的是 WFI 直通 |

`xvm2` 是完整 `make test` 发现的：VM0 vCPU1 的循环每次从 WFI 醒来都会把 CVAL 往后推 100 ms。WFI 不陷入后，pCPU 上任何物理中断（例如 EL2 的调度 tick）都会让 WFI 提前结束（架构允许 WFI 随时完成），deadline 就被一直往后推，自己的 timer 永远不触发。这是用例的问题，不是 hypervisor 的问题；用 CPU_SUSPEND 并以 tick 计数为循环条件后通过。

GoF 对照：没有新模式。这是在已有的每次进入 guest 的钩子（`vcpu_arch_run`，ADR-0015）里加一个判断。

### 不做

- **P-State（SCMI 拦截与校验，共享电压域时取最高请求）**：依赖 HV-010 和真板，记为已知缺口，触发条件是 XL-007。
- **CPU_SUSPEND 直通到固件的 power-down**：现在 guest 的 CPU_SUSPEND 是一次 BLOCK（调度点），pCPU 在 EL2 做浅睡（wfi）。要用固件的深睡，hypervisor 的 idle 循环得自己发物理 CPU_SUSPEND，并在 power-down 后从入口恢复 EL2，只有真板能验证，随 XL-007。
- **DTB 里的 idle/OPP 数据**：归 DM-014。
- **AMD/Intel**：独占核上不拦截 HLT，随各自的 Extended 批次。
- **直接让给目标 vCPU（directed yield）、WFE 相关的动态处理**：不在本票范围内。

## 验证

- **新门禁 `test-qemu-wfi`（profile 是 `svm`，单 VM，vCPU0 独占 pCPU0）**：guest 用 vtimer 做 20 次“arm 1 ms → WFI 直到中断”，然后发 `HC_GUEST_DONE`。
- **完成行**：hypervisor 的完成行 `[hv] SVM HVC: done (x1=…)` 后面追加 `wfi exits N`，即这个 vCPU 的 `stats.wfx`。现有期望行是按子串匹配的，加在括号之后不会影响它们。
- **判定**：期望看到 20 次唤醒，并且 `wfi exits 0`。
- **变异**：
  - 始终置 TWI：`wfi exits` 不为 0，门禁失败；
  - 队列不空时也清 TWI：共享 pCPU 的 `ctxsw`/`preempt` 场景依赖 WFI 让出，应该失败或超时（实际结果写在下文）。
- **既有门禁**：`make host-test`、`make test`、`make test-linux` 全部通过。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 通过 |
| `make test`（4 项静态检查 + 34 个 QEMU 场景） | 通过；`test-qemu-wfi` 20 次唤醒，`wfi exits 0` |
| `make test-linux` | 通过 |
| release Linux 冒烟（`HV_NR_CPUS=4`） | 通过：0 行 hypervisor 日志，`REL_SMOKE_42` 回显 |
| 变异：始终置 TWI | `test-qemu-wfi` 失败（`wfi exits` 不为 0） |
| 变异：队列不空时也清 TWI | `test-qemu-ctxsw` 失败。原来只写了禁止行 `wfi exits 0`，没抓住（实际计数是 1），改成要求 `wfi exits` 至少两位数（`run_svm_test.sh` 新增 `SVM_EXPECT_RE`） |
| 变异：kick 分支不重新置 TWI | 没有门禁失败：少了它只是让出要等到时间片用完，延迟变长但功能不变。记为已知缺口，不为它造计时门禁 |

**关卡② 审查**：独立审查子代理只读审查，没有阻断项。采纳的意见：
1. Major：`handle_wfx` 的 BLOCK 分支走不到，spec 和 current-architecture 的说法是错的，有三个门禁实际改测了别的路径。处理见上文“`handle_wfx` 的 BLOCK 分支从此走不到”；完整 `make test` 又暴露了第四个（`xvm2`）。
2. Minor：包装函数挪到 HV-045 的注释之前；`vcpu_arch_run_asm` 的声明放进 `arch/vm.h`。
3. Minor：`vmexit_asm.S` 和 `arch/vm.h` 里过时的 `vcpu_arch_run` 注释改成 `vcpu_arch_run_asm`。
4. Nit：kick 分支直接写 `cv->arch.hcr_el2`，去掉多余的 `isb`（`eret` 本身是上下文同步）。
