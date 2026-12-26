# Guest 停机请求与拆除、重启的竞态

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

`vm_guest_stop` 处理 Guest 自己的停机与复位：PSCI SYSTEM_OFF / SYSTEM_RESET、看门狗第二次超时、x86 的复位端口。
它置 `stopping`、把各 vCPU 设为 OFF、发生命周期事件，都不在生命周期锁下。
看门狗定时器在 VM 已暂停、正在被拆除时仍可能走到这里（[中断状态缺口](2026-12-26-irq-state-gaps.md)的已知缺口 2）。

## 方案（RED 核实后定稿）

先列全 `vm_guest_stop` 的调用方和各自能否与复位、销毁、重启、另一个停机请求并发，再选最小修法。
候选三个：沿用 `irq_lock` / `irq_shut` 闸门（A）；启动时清 `stopping`（B）；给实例一个代次、丢弃过期的请求（C）。
不引入新锁，除非三者都不够。时间盒：RED 一轮、修复一轮、评审补充一轮。

## 验证

host 竞态测试；ARM 与 x86 门禁；RK3588 回归。

## 调用方

依据 RED 的核实（`rk3588-gates/gstop/red/scope.md`）。

| 调用方 | 架构 | 上下文 | 能否与复位 / 销毁 / 重启并发 |
|---|---|---|---|
| `psci_system_off_vm`（SYSTEM_OFF、SYSTEM_RESET、RESET2） | arm64 | 本 vCPU 的 HVC / SMC 陷入 | 不能：三者都要求已暂停且静默，静默要等每个 pCPU 在安全点应答，陷入结束后才到安全点 |
| `reset_port`（0xCF9）、`sleep_port`（S5） | x86 | 本 vCPU 的 PIO 陷入 | 不能，同上 |
| `vwdt_fire`，看门狗第二次到期 | 两种架构（SP805 与 i6300ESB 共用） | hv_timer 中断，在该 VM 某个 vCPU 的 pCPU 上 | **能**：pCPU 应答暂停后在调度循环里空闲，定时器照样进来；暂停的 vCPU 仍是 RUNNABLE，`vm_any_vcpu_on` 为真 |

三重故障与 SVM SHUTDOWN 不走 `vm_guest_stop`，只停自己这个 vCPU。

另外两类并发是设计允许的，不写测试：
- 单独一次暂停不等陷入结束：这时 `vm_pause` 返回 EALREADY，不提出 restart，VM 停在 OFF，由 Service VM 按事件决定。
- 同一实例的两个停机请求（看门狗复位与 Guest 关机抢跑，或两个 vCPU 同时发 PSCI）：两个都执行，`on_claim` 逐个串行化 vCPU，lifeline 的 seq 加 2，事件取最后写入的那个。和真机上两者抢跑一样，两种结局都合理。

## 留下了什么

**窗口**：`vwdt_fire` 在看门狗锁下判定要复位，放锁后先 `printk`，再 `vm_guest_stop`。
`printk` 持 print_lock 同步写 UART，一行约 40 字节，115200 波特下约 3.5 ms。所以窗口是**毫秒级**，不是 irqgap 那一片写的微秒级。
这是按波特率估算的，没有实测。

按停机请求落地的时间，留下的状态分三种：

| 落在什么时候 | 留下的状态 | 下一个 Guest / DM 看到什么 |
|---|---|---|
| 复位的 `vcpus_off` 之后、启动之前（DM 拉起的 VM2） | `stopping` = 1 留到下次启动；lifeline 变成 GUEST_RESET，seq 加 1 | 新 Guest 的 CPU_ON / SIPI 被拒，只起一个 CPU，直到下一次 `vcpus_off`。DM 在 `guest_load` 之后才排空事件并读 seq，这个 GUEST_RESET 通常被吸收 |
| DM 读过 seq 并 `vm_run` 之后（`printk` 得拖过整个 `guest_load`，实际碰不到，代码上不排除） | 同上，另外新 Guest 的 vCPU0 被置成 OFF | DM 看到 seq 变了，把新实例再复位一次；Guest 表现为刚启动就被重启 |
| 静态 VM1 的 `vm_restart` 期间（销毁加分块清零要几十毫秒，槽位是 EMPTY） | `stopping` 随后被 create 的 `vcpus_off` 清掉；`vm_pause` 不查 lc，对 EMPTY 槽位也成功，restart 和暂停位被写进去 | 新实例带着暂停位，跑不起来；`restart_poll` 再销毁、清零一次，VM1 多重启一次。Service VM 正好暂停着它时，`vm_pause` 失败，VM1 停在 OFF |

都落在同一个槽位的下一个实例上，不跨 VM。

## 设计

**A：`vwdt_fire` 的判定和动作放进同一段 `irq_lock`**（7cc7cd28）：
1. 先取 VM 的 `irq_lock`，再取看门狗锁；
2. 只在 `irq_shut` 未置时计这次到期（`vwdt_on`、定时器空闲、已到期、有 vCPU 在线照旧）；
3. 放看门狗锁，仍在 `irq_lock` 下发脉冲、调 `vm_guest_stop`；
4. 放 `irq_lock` 之后再 `printk`，并 kick 本 pCPU。

拆除的 `dm_irq_shut` 要等这一段做完：拆除开始之前计下的到期在拆除之前做完动作，拆除期间的到期不计数，拆除的 `vwdt_reset` 让看门狗重新开始。
这同时补上了 irqgap 修复里脉冲的一道缝：那时先放看门狗锁、再在 `irq_lock` 下判定，判定和闸门之间还有一段。

```mermaid
sequenceDiagram
    participant W as 空闲的 pCPU：vwdt_fire
    participant S as Service VM 的 pCPU：vm_reset
    W->>W: 取 irq_lock、看门狗锁：irq_shut 为假，第二次到期，算出 RESET
    S->>S: dm_irq_shut(true)：等 irq_lock
    W->>W: vm_guest_stop（stopping=1、vCPU OFF、事件），放 irq_lock
    W->>W: printk，kick 本 pCPU
    S->>S: 置 irq_shut；vcpu_arch_destroy、vcpus_off（stopping=0）、vwdt_reset
    Note over S: 停机请求在拆除之前落地，被拆除自己清掉
    Note over W: 拆除期间再到期：irq_shut 为真，不计数
```

### 锁序与锁下做的事

`lc_lock` → `irq_lock` → 看门狗锁 → virq、vITS、vGIC、Stage-2、定时器、调度队列锁。没有路径持着看门狗锁再取 `irq_lock`：MMIO handler 和 `vwdt_reset` 都不取 `irq_lock`。

`irq_lock` 下，`vm_guest_stop` 做的事：
- 在各 vCPU 的启动认领（`on_claim`）上自旋：启动只在叶子锁下持认领，不取 `irq_lock`；
- kick 该 VM 的 pCPU，不等应答（`spinlock.h` 写明了这条例外）；
- 发 Service VM 的 upcall：取 VM0 的 virq 与中断控制器锁，它们不取 `irq_lock`；
- 静态 VM 还 `vm_pause`（无锁 CAS）并 kick。

`printk` 不在锁下，所以拆除不会为 UART 等上毫秒。`vm.h` 和 `spinlock.h` 的注释写了新锁序和 kick。

### 放弃的方案

| 方案 | 为什么不要 |
|---|---|
| B：启动时清 `stopping` | 只解决“CPU_ON 被拒”；多出的事件、新 vCPU 被置 OFF、静态 VM 多重启一次都不解决 |
| C：实例代次，`vm_guest_stop` 丢弃过期的请求 | 覆盖面与 A 一样，但要加字段、改 `vm_guest_stop` 的接口，波及 5 个调用方和 x86；A 用的是已有的闸门 |

## 测试

- `vwdt_test`：fake `vm_any_vcpu_on` 与 fake `vm_guest_stop` 记下调用时是否持 `irq_lock`；第二次到期时，检查 Guest 是否在线与停机请求必须在同一段 `irq_lock` 里；`irq_shut` 时不发停机请求。
- `vwdt_esb_test`（同一函数的 i6300ESB 前端）：停机请求在 `irq_lock` 下；`irq_shut` 时不计到期。
- `vm_lifecycle_test` 不加：修法不改 `vm_lifecycle.c`，陷入里的调用方由静默排除在外，是设计。

## 结果

提交（在 c1e2ced0 上）：`7cc7cd28 [device_virt][fix] dm: no watchdog reset request outlives a teardown`、`be16449a [tests][test] dm: a watchdog reset request cannot outlive a teardown`。

- **RED**：`vwdt_test` 2 条 FAIL；`make -i host-test` 其余 95 个 PASS（`red/scope.md`）。
- **两个提交上** `make host-test` 都是 100 个 PASS。最终 `vwdt PASS (92 assertions)`（修复提交上 83）、`vwdt_esb PASS (124 assertions)`（修复提交上 123）。
- **构建**：arm64 qemu_virt、qemu_virt release、rk3588，x86 svm、vmx，5 个配置无错误、无警告；arch boundary 检查通过。

### 变异（`green/mutants.txt`）

6 个全部被抓到：

| 变异 | `vwdt_test` | `vwdt_esb_test` |
|---|---|---|
| M1 停机请求之前就放 `irq_lock` | 抓到 | 抓到 |
| M2 不查 `irq_shut` | 抓到 | 抓到 |
| M3 判定在取 `irq_lock` 之前（只在看门狗锁下计到期） | 抓到 | 通过 |
| M4 RED 时的形状：只在看门狗锁下判定，脉冲与停机都不持锁、不查闸门 | 抓到 | 抓到 |
| M5 脉冲在 `irq_lock` 外 | 抓到 | 通过 |
| M6 停机之后不 kick 本 pCPU | 抓到 | 抓到 |

### 门禁、上板与评审

- D，全部通过：`make test`、`make test-linux` ×2、`make test-x86`、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`。
  看门狗复位在两种架构的静态 VM1 与 RT VM2 上都看过：复位那一行仍在重启之前，重启后两个 CPU 都在线。
- RK3588（1 次上电）：Linux 回归通过，VM1、VM2 每次重启后都是两个 CPU。板级配置没有虚拟看门狗，所以本片改动的代码在板上没有执行。
- 独立评审：PASS，没有死锁；两处注释措辞已改。

## 已知缺口

1. **`vm_pause` 不查 lc**：EMPTY 或 CREATED 的槽位也能置上暂停位（`vm.h`）。上面第三种情形就是借它把 restart 带进了新实例；修好之后没有已知的路径还能这样走到它。
2. **从没在 QEMU 或板子上复现过**：交错来自读代码，host 测试只检查锁和闸门的形状；`printk` 的毫秒级是估算。
3. 拆除期间被丢掉的那次到期不再计数：新实例的看门狗从头开始，符合“新实例重新开始”的语义，代码注释写明了。
4. x86 的 i6300ESB 只在 host 测试里走了同一个函数，没有单独的场景。
