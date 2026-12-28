# ARM：guest 触发的日志要有上限

状态：完成（2026-12-24，fix `386cd78f`、test `c5453f7a`）。Jira：HV-1。报告：[ARM：guest 能重复触发的 EL2 日志行限流](../../reports/2026-12-24-arm-guest-log-throttle.md)。

## 问题（读代码所得，待实测）

guest 能随意重复的几条路径每次都在 EL2 打印一行，没有上限：
未知 HVC（vmexit.c:136）、被拒的 SMC（:310）、未知 PSCI（vpsci.c:301）、未处理的系统寄存器（vmexit.c:635）、写 ID 寄存器和读未知 ID 寄存器（:483、:549）、CPU_ON / CPU_OFF（vpsci.c:99、:119）、停掉 vCPU 的两行（:693、:766）。
> 2026-12-24 补：停掉 vCPU 的两行每个 vCPU 只打一次（vCPU 停了，要再触发得先 CPU_ON），不算无上限；真正无上限的是前 6 处，加上审查后补的 `SVM HVC: done`（scope.md Q1、「审查后修订」）。
真机串口 ~~115200 波特，60 字符约 5 ms（推算）~~（2026-12-24 补：已被板上实测取代：调试串口是 1,500,000 波特，一行约 0.3–0.4 ms），期间在 EL2，可能还占着控制台锁。影响：同 pCPU 的 VM 分不到时间，其他 pCPU 打印时排队，真正有用的日志被淹没。

## 要回答

1. 哪些路径 EL0 就能触发，哪些要 EL1；printk 在各配置下是否同步输出、是否持锁、是否关中断；邻居受多大影响（实测）。
2. 现有的几种限流（optee 64 行、set/way 64 行、s2 fault 前 8 行再 1/1024、IOMMU）能否共用一个小实现。
3. 每 VM 计数还是全局计数：一个 VM 不能让另一个 VM 的日志消失。
4. x86 的对应路径是否同样没有上限；共用代码能否一起覆盖。
5. 哪些行是门禁或板上脚本要匹配的，限流后还必须出现（CPU_ON、CPU_OFF、SYSTEM_OFF）。

## 倾向的做法

复用已有的「每 VM 计数，前 8 行，再每 1024 行一行」规则，不加新机制。

## 验证

QEMU 门禁加 RK3588（最多上电 2 次，真机测邻居的最长停顿）。时间盒 1 天。

## 决定（2026-12-24，依据 rk3588-gates/glog/red/scope.md）

- **定位**：日志卫生，不是隔离修复。guest 用自己的 vUART 同样能占用控制台，本片挡不住；报告里必须写明。
- **D1**：6 处无上限的打印（未知 HVC、被拒 SMC、写 ID 寄存器、读未知 ID 寄存器、未处理系统寄存器、未知 PSCI）按「每 VM 每类，前 8 行，再每 1024 次一行」限流。
- **D2**：规则只写一份，s2 fault 的限流改为调用它。OP-TEE、set/way、IOMMU 的限流不动。
- **D3**：计数在 vm_create 清零，guest 自己重启时保留，与 fault_* 一致。
- **D4**：CPU_ON / CPU_OFF 不限流：门禁精确匹配，且每轮热插拔本身就慢。
- **D5**：guest 得到的返回值和异常不变，只是少打印。
- **已知缺口**：vUART 刷屏、热插拔刷屏、OP-TEE 与 set/way 的计数是全局的（一个 VM 会让另一个 VM 的同类行消失）。

### 审查后修订（2026-12-24）

- **D1 补充**：第 7 处是 HC_GUEST_DONE 的「SVM HVC: done」，任何 guest 都能重复，同样限流。
- **D6**：以 UNDEF 结束的系统寄存器行单独计数，不和读零的行共用额度，否则启动时无害的探测会用完额度，之后真正的问题看不到。
- **D7**：被限流的行带上 VM 编号，否则分不清是哪个 VM 的。
- **已知缺口补充**：计数在 guest 自己重启后保留，多次重启后同类的新问题可能不再打印；x86 的「HVC: done」没有上限（2026-12-28 补：已限流，规则相同，见[缺口裁定](2026-12-28-hypercall-gaps.md)）；Service VM 反复分配和释放设备的行没有上限。

## 最终做法（2026-12-24）

按 D1–D7 实现。

- `include/vm.h`：`enum vm_log_kind { HVC, SMC, PSCI, SYSREG, UNDEF, IDREG, DONE }`，7 类，7 处打印（ID 寄存器的写和未知读合为一类，`SVM HVC: done` 单独一类）；`struct vm` 的 `u32 log_count[VM_LOG_KINDS]` 挨着 `fault_reports` / `fault_parks`；内联 `log_count_prints(u32 *count)`（relaxed 原子加，`n <= 8 || n % 1024 == 0`）和 `vm_log_ok(m, kind)`。
- D2：`data_abort.h` 的 `abort_report_prints` 改为调用 `log_count_prints`，行为不变；OP-TEE、set/way、IOMMU 的限流不动。
- D3：`vm_create` 清零 `log_count`，与 fault 计数同处；guest 自己重启（`vm_restart` / `vm_reset`）不清。
- D6：`unhandled sysreg` 按是否 `-> UNDEF` 分到 `VM_LOG_SYSREG` 或 `VM_LOG_UNDEF`。
- D7：每条被限流的行末尾带 ` vm=%u`。
- 计数放在通用的 `struct vm`，因为清零它的是通用的生命周期代码；x86 没有用它。
- 选用的模式：沿用 s2 fault 已有的计数规则，只把它提成一个函数；没有新机制。

门禁与 RK3588 结果见报告。
