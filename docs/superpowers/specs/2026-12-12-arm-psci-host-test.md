# ARM PSCI：分发逻辑的 host 测试，CPU_ON 对挂起中的目标答 ON_PENDING

## 背景与决定

PSCI 分发（`vpsci.c`）以前只在 QEMU 的 psci、lifecycle 场景里测，host 上没有测试。
有些分支在 QEMU 上很难确定性地触发，比如 CPU_ON 的目标正处在 ON_PENDING 窗口，或者随机参数和随机 vCPU 状态
组合起来的情况。

审 CPU_ON 时还发现一处与 PSCI 不符：目标 vCPU 已经被 CPU_ON 授权、但还没被它的 pCPU 选中（ON_PENDING）时，
再来一次 CPU_ON，我们答 ALREADY_ON（-4）。DEN0022 规定这种情况答 ON_PENDING（-5），TF-A
（`lib/psci/psci_on.c`）也是这样答的。在 QEMU 上，这个窗口只有几微秒，所以只能在 host 上测。

决定（2026-12-12）：
- 修正返回码；
- 给 `vpsci.c` 加 host 测试 `tests/host/vpsci_test.c`，在 ASan/UBSan 下跑，链接真实的 vCPU 状态机（`vcpu_state.c`）。

时间盒：一天。属于 epic HV-3。

## 设计

- `psci_cpu_on_guest`：读一次目标状态。ON_PENDING 答 `PSCI_RET_ON_PENDING`（新加，-5），其他非 OFF 状态照旧答 ALREADY_ON。
- `vpsci.c` 的三处内联 `dmb ish` / `dsb ish` 改成调用新头文件 `arch/barrier.h` 里的 `dmb_ish()` / `dsb_ish()`，
  这样 host 测试可以用 `tests/host/arch/barrier.h` 替换它们（host 汇编器没有这两条指令）。做法和现有的
  `tests/host/arch/percpu.h` 替换 `arch/percpu.h` 一样。EL2 生成的指令不变。
- 测试分两部分：
  - 定向表：VERSION、FEATURES（逐个已实现的功能号）、MIGRATE_INFO_TYPE、AFFINITY_INFO 的各种参数、
    SMC32 截断，以及 CPU_ON 的全部副作用：
    - 寄存器文件按热复位编写；
    - 只入队一次、kick 目标 pCPU；
    - HCR 去掉 TVM；
    - ON_PENDING 和 ALREADY_ON 的返回码。

    再加上 CPU_OFF、CPU_SUSPEND、SYSTEM_OFF / RESET / RESET2 各自的 lifeline 事件和回退路径。
  - 随机：20 万次调用，调用方 vCPU、功能号（包括未知 ID）、参数、各 vCPU 的状态都随机。检查：
    - 只有目标从 OFF 变成 ON_PENDING 时才入队，且恰好一次；
    - 只入队调用方所在 VM 的 vCPU；
    - CPU_ON、AFFINITY_INFO 的返回值与目标调用前的状态相符（按 SMC32 截断后的参数算）；
    - 越界下标由 UBSan 抓。
- stub 检查参数：`sched_enqueue` 只接受刚变成 ON_PENDING 的、存在的 vCPU；`cpu_arch_kick` 的 pCPU
  必须小于 NR_CPUS；`vcpu_arch_block` 只能阻塞当前 vCPU；`hv_restore` 用 `longjmp` 回到测试。

设计模式：沿用 host 测试已有的做法（同名头文件 shim + stub 记录调用），不引入新结构。

## 验证

`make host-test` PASS。实测随机部分有 385 次 CPU_ON 落在 OFF 的目标上，374 次答 ON_PENDING，
共核对了 46789 个 CPU_ON / AFFINITY_INFO 返回值。

变异，全部 FAIL：
- 去掉 ON_PENDING 分支；
- CPU_ON 的 Aff0 上界 `>=` 改成 `>`（UBSan：`vcpu_pcpu[2]` 越界）；
- 清零寄存器的循环少清 x30；
- 去掉 OFF→ON_PENDING 的状态迁移；
- 去掉 SMC32 截断；
- CPU_OFF 不调用 `vgic_cpu_off`；
- RUNNABLE 的目标也答 ON_PENDING；
- AFFINITY_INFO 把 BLOCKED_IO 报成 OFF。

最后两个是关卡② 评审发现的漏网变异，随机部分加了按状态核对返回值之后才抓到。

## 不做

- 同一个目标被两个 vCPU 同时 CPU_ON 的竞争：读状态和迁移状态之间没有锁，可能重复编写寄存器文件。
  现在每个 VM 只有 2 个 vCPU，目标关着时只有另一个 vCPU 能发 CPU_ON，碰不到这个竞争。
  `VCPUS_PER_VM` 超过 2 时要改成先用 CAS 占住目标，再编写寄存器文件。
- CPU_ON 入口地址的合法性检查（INVALID_ADDRESS）：KVM 也不查，非法地址让 guest 自己 fault。
