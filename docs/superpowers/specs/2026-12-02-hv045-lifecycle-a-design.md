# HV-045/通用 片 A：VM 生命周期状态机、生命周期锁与钩子

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-02。归属
> [H-227](https://linear.app/jamestam/issue/H-227)（父票 HV-045 / H-208），批次 HV-Dynamic-VM。
> 决定见 [ADR-0037](../../adr/0037-vm-lifecycle-state-machine.md)。本票分两片：片 A（本文）、片 B（hypercall、HSM、lifeline）。

## 设计（片 A）

- `common/vm/vm_lifecycle.c`，接口在 `include/vm.h`：
  - `struct vm` 加 `u32 lc`（`VM_LC_EMPTY / CREATED / STARTED`）与 `struct spinlock lc_lock`。
  - `vm_create(m, cfg)`：EMPTY → CREATED。置 `config`、所有 vCPU 为 OFF、调 `vm_arch_create(m)`（失败保持 EMPTY，
    返回 `VM_LC_ENOSYS` 以外的原错误），再 `vcpu_arch_reset(vcpu0)`。
  - `vm_start(m)`：CREATED → STARTED，vCPU0 置 RUNNABLE。启动时由 `sched_init` 入队；运行期启动的入队与踢
    pCPU 在片 B（`sched_vm_start`，与 `sched_vm_resume` 同形）。
  - `vm_reset(m)`：STARTED 且已暂停、静默 → CREATED。每个 vCPU `vcpu_arch_destroy`、置 OFF，`vcpu_arch_reset(vcpu0)`，
    清暂停位（`vm_resume` 的状态部分；没有可入队的 vCPU）。
  - `vm_destroy(m)`：CREATED，或 STARTED 且已暂停、静默 → EMPTY。先 `vm_arch_destroy(m)`（失败则什么都不变，
    返回其错误——arm64 在 HV-045/ARM 之前返回 `VM_LC_ENOSYS`），再每个 vCPU `vcpu_arch_destroy`。
  - Service VM（槽 0）不能 reset / destroy（`VM_LC_EPERM`）；非法迁移 `VM_LC_EINVAL`；未暂停或未静默 `VM_LC_EBUSY`。
  - 以上全在 `lc_lock` 内；另导出 `vm_lc_lock/unlock` 给 hypercall 层。
- **钩子**：`vm_arch_init` 改名 `vm_arch_create`；新增 `vm_arch_destroy(m)`（int）与 `vcpu_arch_destroy(v)`（void）。
  arm64：create 即原 init；destroy 返回 `VM_LC_ENOSYS`（`ponytail:` 指向 HV-045/ARM）；`vcpu_arch_destroy` 暂为空
  （复位路径会重写 vCPU 的 arch 状态；HV-045/ARM 再清中断控制器 / 定时器残留）。x86 桩：同样的空实现。
  钩子契约表加两行。
- **启动路径**：`vm_init` 对每个配置槽调 `vm_create` + `vm_start`，替换原来的直接调用；行为与输出不变。
- **竞争修复**：`HC_VM_PAUSE` / `HC_VM_RESUME` 在目标的 `lc_lock` 内执行并要求 STARTED；`HC_VM_MEM_REGION` 在锁内
  检查“已暂停且静默”并完成改表——改表期间不会被 resume（HV-046/ARM 评审移交）。锁序：`lc_lock` → `s2_op_lock`。
- 选用模式：State（每个动作函数先检查当前状态再迁移，四个函数合起来就是迁移表）；钩子沿用 ADR-0015 的
  `*_arch_*` 函数接缝。
- **复位不恢复旧状态**（关卡② M1）：create 与 reset 都把每个 vCPU 置为未运行（`launched = false`）、状态以 release
  存为 OFF；否则复位后 vCPU0 会经 `vcpu_arch_resume` 带着复位前的 EL1 状态（MMU 开）跳到内核入口。

## 交给片 B 的清单（关卡② 评审整理）

- 运行期 create 发布新 `config`：`vm_has_pcpu`、安全点、`sched_pause_pending`、`sched_enqueue` 都无锁读各 VM 的配置。
- reset 不清 `io_wait`、io_req 槽、virq 线电平；`vgic_init` 在 reset 里可能与别的 pCPU 向这个已暂停 VM 注入中断竞争。
- `IO_REQ_DONE`、SET_IRQLINE、ptdev 调用不检查 `lc`。
- create 的错误码可能与 `VM_LC_EINVAL` 同值（`stage2_init` 的 -1）：hypercall 层把 create 失败统一成一个答复。
- MEM_REGION 在锁内的时长与 `len` 成正比：定上限或分批。
- 不能 reset / destroy 调用者自己：hypercall 层检查。
- 永远不要在 destroy / create 时把 `pause_state` 清零（纪元必须单调，旧确认槽才不会被误认）。

## 不做（片 B 或别的票）

- create / start / reset / destroy 的 hypercall、HSM ioctl、lifeline 事件（片 B，ABI 1.2）；`HC_VM_QUERY` 报告 `lc`。
- arm64 的 VMID 回收、Stage-2 拆除、PSCI SYSTEM_RESET（HV-045/ARM）；内存清零（HV-035）。
- 运行期 create 的配置来源（片 B 定）。

## 验收

- host `vm_lifecycle_test`（假钩子：从 `pg_pool` 取页当“页表”、位图当“VM 标识”）：每个合法 / 非法迁移；arch
  create 失败保持 EMPTY；arch destroy 失败什么都不变；Service VM 不能 reset / destroy；未暂停 / 未静默 EBUSY；
  create → start → 暂停 → destroy 循环 100 次后页池用量与标识都回到 0。
- `make test-x86-stub`、`make host-test`、`make test`、`make test-linux`（3 次）全绿。
