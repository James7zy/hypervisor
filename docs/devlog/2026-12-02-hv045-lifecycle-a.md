# HV-045/通用 片 A：VM 生命周期状态机与生命周期锁

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-hv045-lifecycle-a.md)，决定见
> [ADR-0037](../adr/0037-vm-lifecycle-state-machine.md)，设计见 [spec](../superpowers/specs/2026-12-02-hv045-lifecycle-a-design.md)。

## 做了什么

- `common/vm/vm_lifecycle.c`：`vm_create / vm_start / vm_reset / vm_destroy`，每个 VM 一个 `lc`（EMPTY / CREATED /
  STARTED）与一把 `lc_lock`；暂停仍是 STARTED 上的暂停字。
- 钩子：`vm_arch_init` → `vm_arch_create`；新增 `vm_arch_destroy`、`vcpu_arch_destroy`（arm64 的 destroy 在 HV-045/ARM
  之前返回“不支持”）。
- `vm_init` 改为对每个配置槽 create + start；`HC_VM_PAUSE / RESUME / MEM_REGION` 在目标的 `lc_lock` 内执行。

## 怎么用（片 B 的 hypercall 会这样调）

```c
if (vm_create(m, cfg) != VM_LC_OK)  /* EMPTY → CREATED：建表、vCPU0 复位 */
    return …;
vm_start(m);                       /* CREATED → STARTED：vCPU0 RUNNABLE（运行期还需入队并踢 pCPU） */
/* … 暂停并等到静默 … */
vm_reset(m);                       /* → CREATED：vCPU 全 OFF 且未运行过，暂停位清掉 */
vm_destroy(m);                     /* → EMPTY：arch 先拆，拒绝则什么都不变 */
```

```mermaid
sequenceDiagram
    participant S1 as Service VM vCPU0
    participant S2 as Service VM vCPU1
    participant L as 目标的 lc_lock
    S1->>L: MEM_REGION：加锁
    S1->>S1: 检查已暂停且静默、改 Stage-2、整 VMID 失效
    S2->>L: RESUME：等待（自旋）
    S1->>L: 解锁
    L-->>S2: 拿到锁，resume 只在改表完成之后发生
```

## 怎么排查

- `HC_VM_PAUSE` / `RESUME` 返回 EINVAL：目标不是 STARTED（例如它的 `vm_arch_create` 失败过、槽位是 EMPTY）。
- `vm_destroy` 返回 `VM_LC_ENOSYS`：arm64 还不能拆 VM（HV-045/ARM）。
- 复位后 guest 一进内核就崩：查 vCPU 是否仍是 `launched`——复位必须让下次进入走 `vcpu_arch_load`。

## 为什么这样做

- 一把锁同时解决两件事：生命周期迁移之间互斥，以及“改表期间不会被 resume”（HV-046/ARM 移交的竞争）。
- 暂停留在暂停字上：HV-004 的纪元 + 每 pCPU 确认已经验证过，并进新状态会出现两个事实来源。
