# HV-045/通用 片 B：运行期生命周期 hypercall 与 lifeline —— 设计

> 2026-12-02。Linear [H-227](https://linear.app/jamestam/issue/H-227)。决定见 [ADR-0037](../../adr/0037-vm-lifecycle-state-machine.md)
> 的“片 B 修订”；片 A 见 [片 A 设计](2026-12-02-hv045-lifecycle-a-design.md)。

## 目标

Service VM 在运行期创建、启动、重置、销毁另一个 VM；guest 自己关机 / 请求重启时 Service VM 能知道。

## 范围（锁定）

- 做：四个 hypercall（ABI 1.2）、`sched_vm_start`、查询字追加生命周期与 lifeline 位、PSCI 关机 / 重启发布 lifeline
  事件、复位丢弃待处理 MMIO、暂停确认前保存仍在硬件上的 vCPU、`HC_IO_REQ_DONE` 进生命周期锁。
- 不做：HSM ioctl（HSM-002）、DM 消费 lifeline（DM-003）、arm64 销毁与 VMID 回收（HV-045/ARM）、内存清零
  （HV-035）、复位时清 virq 认领 / 电平（记为 DM 义务）、MEM_REGION 上限（ADR 修订 9）。

## 设计模式

- **复用**：调度器包装（`sched_vm_pause / resume` 已是“状态变化 + 入队 / 踢核”的 Facade）——`sched_vm_start` 加在
  同一处，hypercall 层不直接碰队列；hypercall 表（Command 表，已有）加四行；生命周期 State（片 A）不变。
- **放弃**：为 lifeline 做 Observer / 订阅表——只有一个消费者（Service VM），一个计数字 + upcall 脉冲足够。

## 时序

```mermaid
sequenceDiagram
    participant G as VM1 (guest)
    participant H as hypervisor
    participant S as Service VM (DM)
    G->>H: PSCI SYSTEM_RESET
    H->>H: VM1 所有 vCPU OFF；lifeline = seq+1 | RESET
    H-->>S: upcall 线脉冲
    S->>H: HC_VM_QUERY(1)：event=2, seq 变了
    S->>H: HC_VM_PAUSE(1)，轮询到静默
    S->>H: HC_VM_RESET(1)：vCPU 全 OFF、未运行过，vCPU0 复位，CREATED
    S->>H: HC_VM_START(1)：sched_vm_start 入队 vCPU0 并踢它的 pCPU
    H->>G: vcpu_arch_load，从入口重新启动
```

```mermaid
classDiagram
    class hypercall {
        hc_vm_create()
        hc_vm_start()
        hc_vm_reset()
        hc_vm_destroy()
        hc_vm_query()
    }
    class vm_lifecycle {
        vm_create()
        vm_start()
        vm_reset()
        vm_destroy()
        vm_lifeline_post()
    }
    class sched {
        sched_vm_pause()
        sched_vm_resume()
        sched_vm_start()
    }
    class vpsci
    hypercall --> vm_lifecycle
    hypercall --> sched
    sched --> vm_lifecycle
    vpsci --> vm_lifecycle : lifeline
```

## 验收

- host：`vm_lifecycle`（ENOMEM、复位丢弃 MMIO、lifeline 计数回绕）、`hypercall`（角色、自身、状态、静默、查询位、
  复位后的完成返回 EBUSY）、`sched`（运行期 start 入队并踢核、被拒不动）、`pause_confirmation`（运行中 / 被踢核
  抢占成 RUNNABLE / BLOCKED_IO 三种驻留都在确认前保存；去掉保存的变体会失败）。
- QEMU：`test-qemu-lifecycle` 与共享核的 `-xvm2`：复位运行中的 VM1 再启动（boot 2），它的 SYSTEM_RESET 到达
  lifeline，Service VM 照 DM 的方式暂停、复位、启动（boot 3），第二个事件序号为 2。
- `make test`（32 项）、`make test-linux` ×3、`make test-x86-stub`。
