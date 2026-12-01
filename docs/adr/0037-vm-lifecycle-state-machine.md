# VM 生命周期状态机：槽位、三个状态与生命周期锁

> **Status:** Accepted（架构师，2026-12-02）。**归属:** HV-045/通用（[H-227](https://linear.app/jamestam/issue/H-227)），
> 批次 HV-Dynamic-VM。**前提:** [[0028-pause-request-vs-execution-confirmation]] 的暂停 / 静默协议、[[0025-stage2-allocator-and-vcpu-scoped-fault]]
> 的 TLBI 协议（HV-046/ARM 修订）。

到 HV-046 为止，VM 只在启动时由 `vm_configs[]` 静态创建并立即运行，“VM 处于什么状态”只能从 vCPU 状态和暂停字
推导；没有创建、启动、重置、销毁这些动作，也没有一个地方能保证“Service VM 改目标的 Stage-2 时，目标不会被
另一个 vCPU 恢复运行”（HV-046/ARM 评审发现的既有竞争）。动态 VM（DM-Core 动态部分）需要这些。

**Decision:** 每个 `vm[]` 槽位有一个生命周期状态 `lc`，取值 **EMPTY → CREATED → STARTED**；“暂停”不是第四个
独立状态，而是 STARTED 上已有的暂停字（ADR-0028），从而只有一个事实来源。所有迁移与 `HC_VM_MEM_REGION` 都在
**每 VM 的生命周期锁**下进行。

```mermaid
stateDiagram-v2
    [*] --> EMPTY
    EMPTY --> CREATED: create（vm_arch_create：二级页表、VMID/ASID；vCPU 全 OFF，vCPU0 复位）
    CREATED --> STARTED: start（vCPU0 RUNNABLE；运行期启动的入队与踢 pCPU 在片 B）
    STARTED --> STARTED: pause / resume（暂停字，ADR-0028）
    STARTED --> CREATED: reset（须已暂停且静默）
    CREATED --> EMPTY: destroy（vcpu_arch_destroy、vm_arch_destroy）
    STARTED --> EMPTY: destroy（须已暂停且静默）
```

## 规则

1. **一把锁**：每个 VM 一个 `lc_lock`（自旋锁）。create / start / reset / destroy / pause / resume 和
   `HC_VM_MEM_REGION` 都先拿它；`MEM_REGION` 在锁内检查“已暂停且静默”并完成改表与 VMID 失效，所以改表期间
   不会被 resume。锁只在 EL2 里持有，不跨越进入 guest；但一次 MEM_REGION MAP 会在锁内逐页改表（每页一次表锁与
   失效），时长与长度成正比，期间同一 VM 的 pause / resume 自旋等待——片 B 定是否给 `len` 设上限。持锁期间会踢
   pCPU、可能打印（`spinlock.h` 的规则写明了这个例外：被踢的 pCPU 与 printk 都不拿生命周期锁）。
2. **前置条件**：reset、对 STARTED 的 destroy 要求目标已暂停且静默（与 `MEM_REGION` 相同）；Service VM（槽 0）
   不能被 reset / destroy。“不能对调用者自己做”由片 B 的 hypercall 层检查（状态机这一层看不到调用者）。
   复位与 create 都把每个 vCPU 置为“从未运行”（`launched = false`），下次进入走 `vcpu_arch_load`，不会恢复复位前的
   CPU 状态。
3. **钩子**（arch，全部只在锁内、目标不运行时调用）：
   - `vm_arch_create(m)`：取代 `vm_arch_init`，建二级页表、分配硬件 VM 标识；失败则保持 EMPTY。
   - `vm_arch_destroy(m)`：拆二级页表、回收标识并失效；之后槽位可再次 create。
   - `vcpu_arch_destroy(v)`：清掉 vCPU 的 arch 状态（中断控制器、定时器、FP），使它可再次复位。
4. **启动路径**：`vm_init` 对每个配置槽做 create + start，行为与以前相同。
5. **范围**：本 ADR 的第一片（HV-045/通用 片 A）落地状态机、锁、钩子与启动路径；create / start / reset / destroy
   的 hypercall、HSM ioctl 与 lifeline 事件是片 B（ABI 1.2）；arm64 的 `vm_arch_destroy` / VMID 回收是 HV-045/ARM，
   在那之前 arm64 的 destroy 返回“不支持”，状态不变。

## Considered Options

- **槽位 + 三状态 + 暂停字（选中）**：暂停的机制（纪元、每 pCPU 确认）已经过 HV-004 验证，把它并进一个新的
  PAUSED 状态会出现两个事实来源；STARTED 上的暂停字足够表达“可以改表 / 可以销毁”。
- **完整的五 / 六状态机（含 PAUSED、RESETTING、DESTROYING）**：否决（当前）：过渡态只在锁内存在，锁外看不到，
  不需要命名；PAUSED 见上。
- **用 busy 标记让 resume 返回 EBUSY**：否决：锁更简单，且同时覆盖了所有迁移之间的竞争。
- **ACRN 的 `vm_state`（POWERED_OFF / CREATED / RUNNING / PAUSED / READY_TO_POWEROFF）**：参照，但 ACRN 的暂停
  是同步的；本工程的暂停是异步请求 + 静默确认，所以暂停留在暂停字上。

## Consequences

- 改 Stage-2 与 resume 之间的竞争消失（`MEM_REGION` 在锁内检查与修改）。
- 状态查询（`HC_VM_QUERY`）以后可以直接报告 `lc`；本片不改它的编码（ABI 只追加，片 B 再加位）。
- 槽位数仍是 `NR_VMS`（静态上限）；动态 create 只能用空槽，配置来源在片 B 定（静态槽描述或 DM 提供）。
- arm64 的 destroy 在 HV-045/ARM 之前不可用；host 测试用假钩子验证通用层的配对调用与 100 次循环不泄漏。
