# HV-033：系统级电源协调（S5 → PSCI SYSTEM_OFF）

**状态**：已完成（2026-12-03）。关卡① 与关卡② 均由架构师批准。
**Linear**：H-184（HV-Extended）。**架构覆盖**：通用的协调逻辑；最后一步 ARM 发 PSCI SYSTEM_OFF，x86 见“不做”。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。

## 现状

- guest 发 SYSTEM_OFF（ARM PSCI；x86 是 PM1a 的 SLP_TYP 5）只停掉它自己的 VM（`vm_guest_stop`），并向 Service VM 发 lifeline。
- 即使所有 VM 都关了，平台也不会断电：每个 pCPU 都空转，直到外部把它杀掉。Service VM 自己关机时也一样。

## ACRN 的做法

- `shutdown_vm` 的结尾检查 `is_ready_for_system_shutdown()`：如果已经没有任何 guest 在运行，就调用 `shutdown_system()`，用 Service VM 留下的 S5 寄存器值让平台断电。
- 关机顺序由 Service VM 负责：它通过 lifeline 让 User VM 关机，然后自己关机。
- hypervisor 只认一条规则：**最后一个关机的 VM 让平台断电**，不管哪个 VM 最后关。

## 决定

### S5

在 `vm_guest_stop` 里，事件是 `VM_LIFELINE_GUEST_OFF` 时，先发 lifeline，然后检查是否所有 VM 都没有开着的 vCPU。如果是，打印一行 `[hv] platform: every VM is off - system off`，再调用新的 arch 钩子 `cpu_arch_system_off()`（noreturn）。

- **只认 OFF 事件**：
  - RESET 不算关机。一个静态 VM 重启时，它的 vCPU 会短暂处于 OFF 状态，重启请求还挂在 `restart` 上，检查时把这种 VM 算作开着。
  - 已知窗口：`vm_guest_stop` 先把 vCPU 置为 OFF，然后才写 `restart`。如果在这两步之间另一个 VM 恰好最后一个关机，平台会在这个静态 VM 重启的途中断电。只有 Service VM 和其他所有 VM 都正在关机时才会碰到。代码里有 `shortcut:` 注释说明。
- **两个 VM 同时关机**：检查前先做一次 seq_cst fence。每个 VM 都是先把自己的 vCPU 置为 OFF，再读其他 VM 的状态，所以至少有一方会看到所有 VM 都已关机。两方都看到也无妨：两次 SYSTEM_OFF 中，先到的那次就断电了。
- **arch 钩子** `cpu_arch_system_off()`（`cpu.h`，与 `cpu_arch_halt` 并列）：
  - ARM 通过 SMC 发 PSCI SYSTEM_OFF，与 `psci_cpu_on` 用同一个 conduit。如果固件返回了（不支持），退回到 `cpu_arch_halt`。
  - x86 暂时就是 `cpu_arch_halt`，见“不做”。

GoF 对照：没有新模式。新钩子沿用 `cpu.h` 里已有的 arch 钩子做法（ADR-0015，相当于 Template Method 的一个原语）；检查放在 `vm_guest_stop` 里，与 ACRN 在 `shutdown_vm` 结尾检查是同一个位置。

### S3：本票不做（范围决定，架构师 2026-12-03）

ACRN 的 S3 需要三样东西：Service VM 发起、`host_enter_s3` 让平台挂起、以及从唤醒向量恢复整个 hypervisor。在 ARM 上对应的是：

- 固件的 PSCI SYSTEM_SUSPEND；
- EL2 从入口重新初始化（GIC、Stage-2、每个 pCPU 的状态）；
- 恢复 Service VM 的上下文。

QEMU virt 的内置 PSCI 不实现 SYSTEM_SUSPEND，门禁无法验证任何一步。按时间盒规则，把它记为已知缺口：guest 的 SYSTEM_SUSPEND 继续返回 NOT_SUPPORTED（`PSCI_FEATURES` 也这么答），Linux 因此不会提供 s2ram。触发条件：真板（XL-007，RK3588）的固件支持 SYSTEM_SUSPEND，并且有挂起需求。

### 不做

- **S3**：见上。
- **x86 的 ACPI S5**：要从 FADT 取 PM1a_CNT 和 `\_S5` 的 SLP_TYP，随 AMD/Intel 的 Extended 批次做。在那之前 x86 的 `cpu_arch_system_off` 只让本 pCPU 停机，其他 pCPU 已经空闲，和现在的行为一样。（2026-12-05 已由 [HV-062](2026-12-05-hv062-x86-s5-design.md) 补上。）
- **Service VM 重启触发平台重启**：这属于 SYSTEM_RESET，不在本票范围内。
- **Service VM 关机时还有 VM 处于暂停或 BLOCKED_IO**：这些 VM 算作开着，所以平台会一直不断电，直到它们关机。ACRN 的 `is_poweroff_vm` 也是这样处理的。与 ACRN 的一处不同：已经创建但还没启动（CREATED）的 VM 没有开着的 vCPU，这里算作关机；ACRN 认为它没有关机。
- **重启失败**：`vm_restart` 失败后，那个 VM 的 vCPU 全部是 OFF，`restart` 也清零了，但没有人再做一次检查。如果此时其他 VM 都已关机，平台会空转，不会断电。这和改动前一样，`shortcut:` 注释写了这一条。

## 验证

- **新门禁 `test-qemu-sysoff`（进 `make test`，profile 是 `svm_dual`）**：
  1. VM0 先发 SYSTEM_OFF；
  2. VM1 等 VM0 停下后再打印一行，然后发 SYSTEM_OFF；
  3. 平台断电，QEMU 自己退出。
- **判定**：
  - 期望行：VM0 的 SYSTEM_OFF 行、VM1 在 VM0 关机后打印的行、平台断电行。
  - `run_svm_test.sh` 新增 `SVM_EXPECT_EXIT=1`：QEMU 必须在超时前自己退出。
  - 期望行的匹配与顺序无关，但如果 VM0 一关机平台就断电，VM1 根本来不及打印，门禁会失败。所以顺序由“VM1 打印过”这件事间接保证。
- **变异**：
  - 不检查其他 VM，第一个关机的 VM 就让平台断电：VM1 的行缺失，失败；
  - 不调 `cpu_arch_system_off`：QEMU 跑到超时，失败；
  - `cpu_arch_system_off` 不发 SMC：同上。
- **既有门禁**：`make host-test`、`make test`、`make test-linux` 全部通过。Linux 门禁里 VM1 和 VM2 先后关机，但 VM0 始终开着，所以平台不会断电。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 通过；`vm_lifecycle` 新增 `system_off_case`，覆盖两种关机顺序、RESET 不算关机、重启中的 VM 算作开着 |
| `make test`（4 项静态检查 + 33 个 QEMU 场景） | 通过；`test-qemu-sysoff` 约 2 秒，QEMU 以 rc=0 自己退出 |
| `make test-linux` | 通过（VM1、VM2 关机时 VM0 开着，平台不断电） |
| `make test-x86` | 通过（9 个场景，0 失败；没有场景会让所有 VM 都关机） |
| QEMU 变异：第一个关机的 VM 就让平台断电 | 门禁失败（VM1 的行缺失） |
| QEMU 变异：不调 `cpu_arch_system_off` / 不发 SMC | 门禁失败（QEMU 跑到超时） |
| host 变异：RESET 也算关机 / 忽略 `restart` | `vm_lifecycle_test` 失败 |

**关卡② 审查**：独立审查子代理只读审查，没有阻断项，也没有 Major。审查确认了几点：调用点都不持锁；内存序论证成立（`vcpu_state_stop` 是 ACQ_REL 交换，后面跟 seq_cst fence）；x86 和 ARM 现有门禁里都没有“所有 VM 都关机”的流程。采纳的意见：
1. `SVM_EXPECT_EXIT` 改为要求 rc=0，排除 QEMU 崩溃退出的情况；
2. §7 钩子清单补上 `cpu_arch_system_off`；
3. 在“不做”里补两条：VM 暂停时平台不断电、与 ACRN 对 CREATED 的处理不同；另补一条重启失败后不会再检查。

没有采纳：退回路径用 `cpu_arch_idle` 循环来保留 shell。这条路径只在平台本来就要断电时才走，不值得为它加代码。

最后这批改动只有注释、文档，以及 `run_svm_test.sh` 里 `SVM_EXPECT_EXIT` 分支的一行。改完后重跑了 `make host-test`、`test-qemu-sysoff` 和 `test-qemu-dual`，都通过；完整的 `make test` 是在这批改动之前跑的。
