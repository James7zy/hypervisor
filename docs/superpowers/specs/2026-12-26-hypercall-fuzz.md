# hypercall 参数的随机测试

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

Guest 侧的入口（指令译码、vPCI、vITS、DM 设备）都有了随机测试，hypercall 还没有。两类调用方：

- **普通 Guest**：能发任何 HVC / SMC，包括它无权使用的编号。必须一律拒绝，不留副作用。
- **Service VM**：有特权，但参数仍来自内核模块转交的用户态数据；错误的 vmid、地址、长度、并发的生命周期操作不得让 EL2 崩溃、
  越过所有权规则（改到别的 VM、hypervisor 自己的内存、已直通设备的 BAR）或泄漏引用。

## 方案（RED 核实后定稿）

- host 侧：在现有 `hypercall_test` 的基础上（真实的 `hypercall.c`、`vm_lifecycle.c`、Stage-2 表），按种子生成调用序列，用影子模型核对结果；
- 真机与 QEMU 侧：若 `tests/svm` 的场景能便宜地做到，由裸机 Service VM 与普通 Guest 在 EL2 上发随机 hypercall（2026-12-26 补：不新增，理由见“EL2 场景”）；
- 检查项：不崩溃、不死循环；错误返回后状态不变；普通 Guest 的特权调用一律被拒；映射只落在允许的窗口；引用计数与锁在序列结束时归零；VM 可以正常销毁重建。
- 发现的缺陷在同一片修复；牵涉面大的记成已知缺口。

时间盒：RED 一轮、修复一轮、评审补充一轮。

## 验证

host 长种子在 D 上以普通进程运行；若改了 hypervisor，跑两种架构门禁与 RK3588 回归。

## 调用面

依据 RED 的盘点（`rk3588-gates/hcfuzz/red/scope.md`）。arm64 经 HVC（SMC 的 OEN 0/4/5/6 走同一处理函数），x86 经 VMMCALL / VMCALL。
参数从 x1..x5 拷进来，调用者是当前 vCPU 的 VM，不能由参数冒充。分发是线性查表：角色不符回 EPERM，未知编号回 ENOSYS。
只有 VERSION 和 VM_QUERY（只查自己）对任何 VM 开放，其余只给 Service VM。

| 调用 | 目标 | 主要校验 | 锁 |
|---|---|---|---|
| VM_QUERY | 普通 Guest 只能查自己 | vmid 高位 → ENODEV | 无 |
| PAUSE / RESUME、CREATE / START / RESET / DESTROY | 不能是自己 | 状态机；RESET / DESTROY 要已暂停且静默 | `lc_lock`（START 先 `affinity_lock`） |
| SET_AFFINITY、SET_MMIO_WINDOW | 不能是自己 | 只在 CREATED、post-launched | `lc_lock` |
| IO_REQ_PAGE / IO_REQ_DONE | DONE 不能是自己 | vCPU 号 | DONE：`lc_lock` |
| MEM_REGION | 不能是自己 | 已暂停且静默；post-launched 只在窗口内；不碰直通 BAR；MAP 的源在 Service VM 的 RAM；失败回滚 | `lc_lock` → Stage-2 锁 |
| GPA2HPA | 任意（缺口 S2） | — | Stage-2 锁 |
| IRQLINE | 可以是自己 | 线号、op、可路由 | 修复前只有 `virq.lock`；修复后 `irq_lock` → `virq.lock` |
| INJECT_MSI | 不能是自己 | arch：data 高 32 位、DeviceID 上限 | 修复前只有 vITS 锁；修复后 `irq_lock` → vITS 锁 |
| PTDEV_ASSIGN / RELEASE、IRQ_THROTTLE、DEV_ASSIGN / DEASSIGN | 见缺口 S3 | 上限、状态 | `lc_lock` → 各自的表锁 |

## 竞态：拆除之后仍有中断送进 VM

- **F1（中）IRQLINE**：先查“目标有 vCPU 在线”，再拉线或打脉冲，两步之间不持锁。另一个 pCPU 上的 RESET 或 DESTROY 落在中间时，`dm_lines_off` 已经释放了 DM 的线，这次调用又把线认领为 DM 的并拉高；下一个 Guest 启动时线仍是高的。
- **F2（低–中）INJECT_MSI**：同一个窗口，检查之后不持锁就交给 arch。arm64 的 vITS 多半因复位后 CTLR 清零而拒绝，但 `vits_inject_msi` 解锁后才 `vgic_inject_spi`，复位落在这之间仍会把 LPI 挂到已复位的 vCPU；x86 的 `deliver_ipi` 也是逐个 vCPU 看 OFF。
- **评审补出的两处（早于本片，在本片修）**：
  - **限流窗口结束时的延迟投递**：`throttle_end` 放掉 `virq.lock` 之后才投递它攒下的边沿，`virq_throttle_reset` 不等已经过了那一步的投递。
  - **直通设备的中断**：在复位静默设备之前、在另一个 pCPU 上收到的中断。arm64 的 unbind 在重新 bind 时会再清一次线的 pending，但 vITS 来的 LPI 留了下来。
- **谁会碰到**：HSM 的 irqfd 在 eventfd 唤醒回调里、任意 CPU 上调 IRQLINE，与 DM 的生命周期线程无关，而且 irqfd 槽跨 RESET 保留；DM 做暂停→复位→启动时，vhost 后端照常发信号。MSI 来自 DM 的设备线程；直通中断与限流定时器在任意 pCPU 上。
- **只在 host 测试里复现**：都由单线程的测试在拆除的各个点上模拟“另一个 pCPU 的投递”。QEMU 和 RK3588 上没有复现，可达性来自读代码，不是实测。

```mermaid
sequenceDiagram
    participant S as 中断源（IRQLINE / MSI / 直通 / 限流，pCPU A）
    participant R as RESET（pCPU B，持 lc_lock）
    Note over S,R: 修复前
    S->>S: 检查：有 vCPU 在线
    R->>R: vCPU 全关、清 pending，dm_lines_off
    S->>S: 投递：线重新拉高 / LPI 挂上
    Note over R: 下一个 Guest 带着旧中断启动
    Note over S,R: 修复后
    S->>S: 取 irq_lock，irq_shut 为假，投递，放锁
    R->>R: 取 irq_lock 置 irq_shut（等上面的投递做完）
    R->>R: vCPU 全关、清 pending，dm_lines_off，静默设备
    S->>S: 取 irq_lock：irq_shut 为真，丢弃（电平源保持 asserted）
    R->>R: 清 irq_shut，然后 ptdev_reset_vm 重新 bind
    Note over S: 直通源此后送达下一个 Guest；DM 的调用在 START 前仍因 vCPU 全关回 ENODEV
```

## 设计

- **每个 VM 一把 `irq_lock` 和一个 `irq_shut` 标志**（`vm.h`）。所有中断源都在锁下检查标志再投递：
  - `HC_VM_IRQLINE`、`HC_VM_INJECT_MSI`：`irq_shut` 或没有 vCPU 在线就回 ENODEV；
  - 直通的 INTx（`ptdev_irq`）与 MSI（`ptdev_msi_irq`）：`irq_shut` 时丢弃；电平源不被确认，保持 asserted，直到重新 bind 或释放；
  - 限流窗口结束（`throttle_end`）：`irq_shut` 时什么也不投，`virq_throttle_reset` 随后清掉窗口。
- **关**：`vm_reset` 与 `destroy_locked`（`vm_restart` 也经过它）在 `teardown_check` 通过后、第一步拆除之前，在锁下置 `irq_shut`。这一步会等正在进行的投递做完。
- **开**：
  - reset：在 `vm_arch_reset` 之后、`ptdev_reset_vm` 重新 bind 之前清掉。重新 bind 时仍 asserted 的源属于下一个 Guest，不能丢；这时 vCPU 全关，DM 的调用在 START 之前照样被拒。
  - destroy：结束时（EMPTY）清掉；arch 拒绝 destroy 时立即清掉。
- **为什么不改复位的顺序**：把“清 pending”挪到设备静默之后，仍挡不住另一个 pCPU 上已经过了检查、正在投递的那一次，所以仍然要这个标志。
- **残留情形**：拆除期间到达的电平直通源被丢弃后保持 asserted、不被确认，直到 reset 的重新 bind（交给下一个 Guest）或 destroy 的释放。
- 拆除只为写一个标志持 `irq_lock`；锁下不等任何别的 pCPU（kick 不等应答，`spinlock.h` 的例外写明了这一条）。
- `vm_start` 用 release 存储发布启动 vCPU 的状态，与 `vm_restart` 一致。

### 放弃的方案

| 方案 | 为什么不要 |
|---|---|
| 检查和投递都放进 `lc_lock`（RED 的原型） | RESET / DESTROY / 静态 VM 重启持 `lc_lock` 做完功能复位（约 100 ms，最坏约 2 s），MEM_REGION 持它改长区间；irqfd 的 IRQLINE（eventfd 唤醒，原子上下文）或设备中断会在 EL2 关着中断自旋这么久。拆除中途的测试用闹钟抓住了它（变异 H10） |
| try-lock `lc_lock` | 运行中的 VM 在暂停 / 恢复、MEM_REGION、IRQ_THROTTLE、PTDEV 期间会丢边沿和 MSI |
| 先投递、再复查、错了撤回 | 电平线可以放掉，已经挂进 vCPU 的边沿或 LPI 撤不回来 |
| 改复位的顺序 | 见上，挡不住正在投递的那一次 |

### 锁序

`lc_lock` → `irq_lock` → {`virq.lock`、vITS 锁、vGIC 锁、Stage-2 锁（`s2_op_lock`，vITS 读表）、定时器锁、调度队列锁}；`ptdev_lock` 在拿 `irq_lock` 之前放掉。

- `irq_lock` 的拿法：各中断源入口不持其他锁；拆除里，在 `lc_lock` 下、内部什么也不套。
- 持内层锁的路径从不拿 `lc_lock` 或 `irq_lock`：生命周期调用只来自 hypercall 入口和调度循环的 `restart_poll`，都不持锁。所以没有环。
- 锁下的等待：kick 不等应答；vITS 读表时的 Stage-2 锁可能被别的 VM 的 MEM_REGION 占一次 Stage-2 操作。这对每个 MSI 本来就存在，现在也会让拆除置标志晚这么久；占锁的一方不需要本 VM 的任何东西，不成环。
- 目标是自己（IRQLINE 给 VM0）：VM0 不会被拆，`irq_shut` 从不置位。

### 热路径代价（估算，未测）

每次投递多一次无争用的 ticket 锁（两次原子操作，A76 上估 50–100 ns，pCPU 之间缓存行来回时 100–200 ns）。
arm64 的 MSI 本来就按目标 VM 串行（vITS 锁），`irq_lock` 把 `vgic_inject_spi`（SPI 锁、kick、`sched_wake`）也盖进去，估每个 MSI 0.5–2 µs。
门禁应量：vhost-net 多队列到 VM2 的吞吐与 INJECT_MSI 速率；VM2 暂停、复位、启动期间中断投递的延迟没有 100 ms 以上的离群值。

## 随机测试与影子模型

- **位置**：`tests/host/hypercall_test.c` 的 `test_fuzz`，同一个二进制，`make host-test` 默认跑种子 1、20 万步，ASan 下几秒。
- **链接的真实代码**：`hypercall.c`、`vm_lifecycle.c`、`virq.c`、`ptdev.c`、`irq_owner.c`、`io_req.c`、`vm.c`、arm64 的 `s2_table.c`、`pgpool.c`。
- **每一步**：1/16 让目标的 pCPU 应答暂停；1/16 让 vCPU0 进入 BLOCKED_IO 并把请求标成完成；4/16 直接做生命周期调用；其余随机挑一个编号。
  调用者 1/4 是普通 Guest、3/4 是 Service VM；Service VM 的参数一半“像样”（合法 vmid、窗口内地址、已映射页、跨 2 MB 的 MAP 等），其余取边界值或纯随机。
- **影子模型**：每个 VM 的生命周期状态，每页的映射（IPA → PA）。检查：
  - 普通 Guest 只有 VERSION 和查自己成功，其余回确切的 EPERM / ENOSYS / ENODEV，状态摘要不变；
  - Service VM 被拒的调用不改状态（IO_REQ_DONE 回收死槽除外）；生命周期结果符合状态机；
  - MEM_REGION 成功时目标停着、落在窗口内、页的前后状态符合操作，失败时页不变；
  - 不在 STARTED 的 VM 不持有 DM 的线；
  - 结束时全部 destroy + create，表页数回到初值，PTDEV 认领的 irq_owner 全部释放。
- **竞态**：`race_hook` 装在 `vm_arch_virq_route` 与 `vm_arch_inject_msi` 的假实现里，在检查之后做 RESET / DESTROY；调用持着复位要拿的锁时，把复位推到调用返回后（单线程里等锁的等价物）。
- **定向用例**：`test_irqline_races_reset`、`test_inject_msi_races_reset`；第三个用例在拆除进行中（destroy 的第一个 arch 步骤、每个 vCPU 的拆除、设备静默时）触发每一种源：DM 的两个调用、直通的边沿线与 MSI、攒着一个边沿的限流窗口。要求什么也送不进 VM，调用立刻被拒而不是等拆除（等了就由闹钟判失败），VM 运行后或 arch 拒绝 destroy 后又都能用。
- **fuzz 还检查**：两次调用之间没有 VM 停在 `irq_shut`。
- **覆盖与重放**：结束时打印每个编号“成功 / 总数”，并断言表里每个编号至少成功一次、未知编号从不成功；`HCFUZZ_SEED`、`HCFUZZ_STEPS` 重放，`HCFUZZ_TRACE=1` 逐条打印。

## 结果

提交：`eab72f10 [kernel][fix] vm: no interrupt reaches a VM while it is torn down`、`5efbc261 [tests][test] hypercall: fuzz the calls and race them with a teardown`。

- **RED**（`red/`）：`hypercall FAIL (621 assertions)`：F1 的定向用例 3 条、F2 的 1 条、fuzz 的 2 个检查；其余 94 个二进制通过。`red-run.log` 里种子 1–4 都失败。
- **最终提交**（`green/fold2/`）：`make host-test` 全部通过，`hypercall PASS (687 assertions)`（修复提交单独为 608 条）；种子 1–8 都 PASS。
  评审第二轮前的 aca3af34 / 7f71018a（652 条断言）另跑过 101、202、9001、31337。eab72f10 相对 aca3af34 只多了锁规则的注释，四种配置的 `hypervisor.bin` 逐字节相同。
- **构建**：9 个配置（qemu_virt 与其 SMMU 剖面、rk3588 与其 SMMU 剖面、static、svm 与 svm SMMU、x86 svm / vmx）无错误、无警告。
- **长种子**：
  - 第一轮：D 上种子 1000–1399、每个 100 万步，398 / 400 通过；1241、1381 的失败在测试自身（影子只跟踪 ≤16 页的区间，静态 VM 合法地 MAP 了 4097 页），改测试后两颗重放 PASS。这一轮用的是 RED 的 `lc_lock` 原型修复和提交前一版测试。
  - 第二轮：RED 在 3514aa32 上重跑种子 1000–1399、每个 100 万步（`red/long2/`）：400/400 通过。3514aa32 是评审前的测试提交（637 条断言），不是最终的 5efbc261；直通、限流两处源和重开点的检查不在这一轮里。同一份测试在去掉 IRQLINE / INJECT_MSI 的 `irq_lock` 后失败（`red/long2/revert-irq-lock.log`），说明它看得到这处竞态。
- **覆盖**：fuzz 里编号 1、0x400、0x502、0xffff 从不成功。0x400 已退役，0xffff 是未知编号；0x502 是故意放进去的未定义编号，1（HC_GUEST_DONE）在分发表之外处理。分发表的 23 项每项至少成功一次。

### 植入缺陷（RED，在原型修复之上，种子 1–4）

| 植入 | fuzz | 原有定向测试 |
|---|---|---|
| p1 GPA2HPA 放开给任意 VM | 4/4 | 抓到 |
| p2 MEM_REGION 只查暂停不查静默 | 4/4 | 抓到 |
| p3 去掉 post-launched 窗口检查 | 4/4 | 抓到 |
| p4 复位不调 `dm_lines_off` | 4/4 | 原有用例没抓到，新的竞态用例抓到 |
| p5 释放 ptdev 不还 irq_owner | 4/4 | 抓到 |
| p6 MAP 失败不回滚前缀 | 3/4 | 抓到 |
| p7 普通 Guest 可查任意非 VM0 的 VM | 4/4 | 没抓到，只有 fuzz 抓到 |

### 变异（`green/mutants.txt` 与 `green/fold/mutants.txt`，默认种子）

- 第一版修复的 11 个（H1–H11）最终都被抓到：H5–H7 补上“重开”的检查后才被抓到；H8、H9 第一次的改法让测试挂死，重做后被抓到；H10、H11 由闹钟报 `a line or MSI call waited for a teardown`。
- 评审后的修复上跑了 11 个，9 个被抓到：
  - P1、P2（直通 INTx / MSI 不看标志）、T1（限流不看标志）、K2（destroy 在 arch 之后才重开）、K3（reset 过早重开）、K5（reset 永不重开）被抓到；
  - 复跑的 H1、H3、H8、H10 被抓到；
  - **K4 存活**（reset 改在重新 bind 之后才重开）：单线程里在 `ptdev_reset_vm` 与 `vm_reset` 结束之间，没有一个点能触发一个等着 `ptdev_lock` 的源，只由注释钉住；
  - **Z1 存活**（`vm_start` 改回普通存储）：内存序的改动，host 测试看不出来。

## EL2 场景

不新增。`tests/svm/cases/gfuzz.c` 已由普通 Guest 在 EL2 上发随机 HVC / SMC，覆盖全部 Service VM 编号并核对 EPERM / ENOSYS / ENODEV。
Service VM 侧的竞态在真机上要命中检查与投递之间的几条指令，而且 RESET / DESTROY 会合法地拆掉场景里的 VM，不满足“便宜”。

### 门禁、上板与评审

- D，全部通过（aca3af34 / 7f71018a，hypervisor 二进制与最终提交相同）：`make test`、`make test-linux` ×2、`make test-x86`、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`。
- 性能：新旧 hypervisor 交替启动 20 次（旧的一次超时，无数据）。中位数变化：blk 读 −1.6%、写 −1.6%，net 收 +2.1%、发 +0.5%，都在波动之内。
- 没有测量：IRQLINE / INJECT_MSI 在重启期间的延迟（没有现成的场景，由 host 测试的 alarm 覆盖“是否等待”）；直通中断多一把锁的开销（没有可用的带流量场景）。
- RK3588（2 次上电）：Linux 回归通过，包括 VM2 启动与回收、PMU、SEA、VM1 重启后直通网卡可用。
  “VM2 带 virtio 负载反复重启”这一步因驱动脚本的错误没有跑成，不是本片的失败；留给下一片的上板验证。
- 独立评审：第一轮 PASS，三个 Minor；其中两处泄漏（限流窗口、直通中断）早于本片，已在本片修掉。第二轮 PASS：无死锁；指出“检查后放锁再投递”没有测试钉住，已补 `test_sources_race_reset`，三种这样的变异（限流、直通 INTx、直通 MSI）都被抓到。

## 已知缺口

1. **S1 静态 VM 的 MEM_REGION 不保护运行期分配的平台设备窗口**：没有窗口限制是 ADR-0038 有意保留的，只挡 PCI BAR。Service VM 可以 UNMAP / PROTECT `pt_mmio` 窗口里的一页，之后 deassign 整段 UNMAP 回 EBUSY，设备留在那个 VM 直到 destroy。只伤 Service VM 自己，可恢复。
   2026-12-28 补：已修。deassign 改为逐页撤，只撤仍是 GPA = HPA 的页，有洞也能收回设备；MEM_REGION 不加拒绝。现有 hsm.ko 发不出这个序列，见[缺口裁定](2026-12-28-hypercall-gaps.md)。
2. **S2 GPA2HPA 不走 `vm_arg_target`**：可以查自己和 EMPTY 槽；非法 vmid 回 EINVAL，而别的调用回 ENODEV。
   2026-12-28 补：接受。只读且安全；错误码在 ABI v1 冻结。MEM_REGION、IRQLINE、PTDEV 对超宽 vmid 同样回 EINVAL。
3. **S3 IRQLINE 与 PTDEV 允许目标是调用者自己**；非 PCI 的 `ptdev_settle` 在加锁和生命周期检查之前。注释说是有意的（让调用者自己的 vCPU 排干）。
   2026-12-28 补：接受。只影响调用者自己。
4. **S4 SET_MMIO_WINDOW 只查对齐与回绕**，不查窗口是否盖住目标的 vGIC / ITS doorbell。只在 CREATED 时可设，在 Service VM 的信任范围内。
   2026-12-28 补：接受。只伤目标 VM 自己，Guest 选不了窗口。
5. **S5 x86 的 HC_GUEST_DONE 每次都打印**，没有经 `vm_log_ok` 限流（早已记为已知缺口）。
   2026-12-28 补：已修。与 arm64 相同：每 VM 前 8 次打印，之后每 1024 次一行。
6. **S6 `trace_2l` 在角色检查之前**：普通 Guest 被拒的调用也进 trace。trace 只在调试构建里，没有安全影响。
   2026-12-28 补：接受。每次陷入本来就记一条 trace，挪位置挡不住，还会丢掉被拒调用的记录。
7. 只有 arm64 的 Stage-2 表进了 fuzz，x86 NPT / EPT 没有随机化。
8. ~~**vUART 与虚拟看门狗的脉冲不经 `irq_shut`**：`vuart.c`、`vwdt.c` 的 `virq_pulse` 没有走这道门，拆除期间仍可能打进 VM。~~
   后果是下一个 Guest 多收一次边沿中断，不会让线一直有效。发给 Service VM 的 upcall 不受影响：VM0 不会被拆除。
   2026-12-26 补：已关。`vuart_rx` 与 `vwdt_fire` 在 `irq_lock` 下、`irq_shut` 未置且有 vCPU 在线时才发脉冲；新发现 `vwdt_fire` 的复位分支在拆除中途仍可能置 `stopping`，见[中断状态缺口](2026-12-26-irq-state-gaps.md)（同日补：已修，复位请求也在同一段 `irq_lock` 里，见 [Guest 停机竞态](2026-12-26-guest-stop-race.md)）。
9. **`vm_arch_destroy` 若拒绝拆除**，期间丢掉的直通中断不会补发。现在两种架构都不会拒绝，此路径不可达。
