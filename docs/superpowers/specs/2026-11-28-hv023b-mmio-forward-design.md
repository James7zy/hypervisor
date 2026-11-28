# HV-023b：MMIO 未命中转发与 IO 等待/唤醒

> **Status:** 设计（关卡①）。日期 2026-11-28。范围锁：单切片、一个会话。
> Linear [H-149](https://linear.app/jamestam/issue/H-149/hv-023-mmio-trap-框架)。
> 前置：HV-023a（ISV=0 本地模拟）、HV-025b（共享页映射 + `HC_IO_REQ_PAGE`）已合入。

## 背景与事实

HV-023a 把已注册设备区的 MMIO 变成本地模拟；未命中设备区的访问仍 fail-closed
（`mmio_bus_dispatch` 返回非零 → `data_abort_report` + `park_current_vcpu`）。
HV-025b 给了每 VM 一张 Service VM 可见的 io_req 页和查 GPA 的 hypercall，但没有消费者。

本片把这条链闭起来：用户 VM 的未注册 MMIO fault → 发布 io_req → 阻塞该 vCPU →
Service VM 处理并写 COMPLETE → 通知 hypervisor → 回填寄存器、唤醒 → guest 续跑。
测试用 dual SVM：VM0 扮演 Service VM 轮询并完成，VM1 发起读/写。

已确认的代码事实：

- `mmio_bus_dispatch()` 把“无 region”和“handler 失败”都返回 -1；转发只看前者，
  需要新的只查询接口。
- `data_abort_mmio.c` 的 ISV=1 路径已有 `srt`、`size`、`is_write`、`acc.data`；
  ISV=0 路径按元素 dispatch，pair/writeback 的远端回填复杂。
- 调度器：`VCPU_BLOCKED` 只由 `sched_wake()` 唤醒，且 PSCI CPU_SUSPEND 的保留约定
  是“任何中断都可唤醒”；IO 等待不能被普通注入唤醒，必须是独立状态。
- `sched_vm_resume()` 只重排 RUNNABLE/ON_PENDING，不会伪造阻塞唤醒。
- `hv_restore()`（`arch/vm.h`，noreturn）是阻塞后 unwound 到 run loop 的既有出口。

## 目标

1. 新增 vCPU 状态 `VCPU_BLOCKED_IO` 与事件 `VCPU_EV_BLOCK_IO` / `VCPU_EV_WAKE_IO`；
   `sched_wake_io()` 只唤醒该状态，`sched_wake()` 不碰它。
2. MMIO 未命中的 **ISV=1 单寄存器访问**：用户 VM（非 Service VM）发布 io_req 并阻塞；
   已在 `make test` 的本地设备路径不变。
3. 新 hypercall `HC_IO_REQ_DONE`（module IO, index 1）：Service VM 完成一个请求后
   通知 hypervisor；handler 校验 COMPLETE、回填目标 GPR/ELR、释放 slot、唤醒 vCPU。
4. 新 arch 钩子 `vcpu_arch_io_complete(v, value)`，把架构寄存器写回留在 arch 内
   （通用层不出现 `elr_el2` 等名字）。
5. dual SVM 端到端场景：VM1 读 `0x09010000` 得到 VM0 写的 magic，VM1 写一个值由
   VM0 校验；验证阻塞/唤醒与读写两个方向。

## 非目标

- 不做 ISV=0 / LDP/STP / writeback 的远端回填；这些仍 fail-closed。Linux 设备访问在
  QEMU 上通常 ISV=1；未覆盖形态在报告里记缺口。
- 不实现 `completion_polling`、超时、取消、`kernel_handled` 快路径。
- 不处理 Service VM 自己的未注册 MMIO（仍 park）；不实现真实 DM/HSM。
- 不做 SYSTEM_OFF 时清理 PENDING slot；记已知缺口。
- 不引入等待队列/事件通道；一个 slot 一个 vCPU，状态机足够。

## 状态机扩展

```mermaid
stateDiagram-v2
    [*] --> OFF
    OFF --> ON_PENDING: CPU_ON
    ON_PENDING --> RUNNABLE: PICK
    RUNNABLE --> RUNNING: LOAD
    RUNNING --> BLOCKED: SUSPEND
    BLOCKED --> RUNNABLE: WAKE (any IRQ)
    RUNNING --> BLOCKED_IO: BLOCK_IO (MMIO miss)
    BLOCKED_IO --> RUNNABLE: WAKE_IO (HC_IO_REQ_DONE)
    RUNNING --> RUNNABLE: YIELD
    OFF --> [*]
```

不变式：

- `sched_wake()` 只对 `BLOCKED` 生效；`sched_wake_io()` 只对 `BLOCKED_IO` 生效。
- `sched_vm_resume()` 跳过 `BLOCKED_IO`，不伪造完成。
- `PSCI_AFFINITY_INFO` 把 `BLOCKED_IO` 计为 ON（vCPU 仍然“开机”）。
- `vcpu_state_stop()` 可从任意状态转 OFF。

## 转发路径

```mermaid
sequenceDiagram
    participant G1 as VM1 vCPU0
    participant E as EL2 (data_abort_mmio)
    participant P as VM1 io_req page
    participant S as VM0 (Service)
    participant H as hypercall
    G1->>E: load 0x09010000 (Stage-2 translation fault)
    E->>P: io_req_publish(slot0, READ, addr, size)
    E->>E: state RUNNING→BLOCKED_IO, vcpu_arch_block, hv_restore
    S->>P: acquire PENDING, 写 value=magic, release COMPLETE
    S->>H: HC_IO_REQ_DONE(vmid=1, vcpu=0)
    H->>H: 校验 COMPLETE + BLOCKED_IO
    H->>G1: vcpu_arch_io_complete: x[rt]=value, ELR+=4
    H->>P: io_req_release → FREE
    H->>E: sched_wake_io → RUNNABLE + enqueue + kick
    G1->>G1: 从下一条指令续跑，读到 magic
```

- **触发**：ISV=1、`mmio_bus_has(ipa)` 为假、faulting VM 不是 Service VM、该 VM 的页
  已注册、slot 发布成功。任一不满足 → 保持原 fail-closed。
- **等待上下文**：`struct vcpu` 增加通用字段
  `struct { bool active; bool is_write; u8 rt; } io_wait;`；`rt` 来自 ISS.SRT。
- **阻塞**：先发布，再 `vcpu_state_step(BLOCK_IO)`；CAS 成功后置 `io_wait.active`。
  CAS 失败则释放 slot 并 fail-closed。随后用 **put 式保存** `vcpu_arch_put(v)`
  （vGIC 影子 + vtimer 以 IMASK 保存，过期 deadline 在 resume 时重新拉起），再
  `hv_restore()`。不用 `vcpu_arch_block`：那是 SUSPEND 的“定时器保持 live 作为唤醒源”
  语义；IO 等待的唤醒源是 hypercall，pCPU 会切换到别的 vCPU。
- **完成**：`vcpu_arch_io_complete()` 只在 `io_wait.active` 时写 `x[rt]`（写访问跳过）
  并 `ELR += 4`，清 active。之后 `io_req_release` 与 `sched_wake_io`。
- **瞬态**：发布 `PENDING` 先于 `BLOCK_IO` CAS，Service VM 可能在这条窗口内写
  `COMPLETE` 并调 `HC_IO_REQ_DONE`，此时目标还是 `RUNNING`，DONE 返回 `HC_EBUSY`；
  Service VM 必须重试（有界）。

## Hypercall

| 项 | 值 |
|---|---|
| id | `HC_IO_REQ_DONE = HC_ID(HC_MOD_IO, 1)` = `0x87000201` |
| 角色 | Service VM |
| `a1` | 目标 vmid |
| `a2` | 目标 VM-local vCPU 索引 |
| 成功 | `HC_OK`，slot 已释放、目标 vCPU 已唤醒 |
| 失败 | `a1` 非法/自身/未知 vmid `HC_ENODEV`；`a2 >= VCPUS_PER_VM` `HC_EINVAL`；slot 非 COMPLETE 或 vCPU 非 `BLOCKED_IO` `HC_EBUSY`（可重试） |

`HC_VERSION` 升到 0.4；hcall host/SVM 期望同步。

## 设计模式检查

复用现有 vCPU 状态机（事件/迁移表）与 arch 钩子模式（`vcpu_arch_*`），不为 IO 等待
新建队列或事件通道；io_req 页的 slot 本身就是每 vCPU 的等待槽。没有重复实现已有模式，
也没有为了“模式”增加间接层。

## 验证

- **Host**：
  - `vcpu_state_test`：新状态/事件加入合法边与非法矩阵；`BLOCKED_IO` 不被 `WAKE`
    （普通唤醒）带走；`vcpu_state_race_test` 同样覆盖。
  - `sched_test`：`sched_wake_io` 只从 `BLOCKED_IO` 入队并 kick；`sched_wake` 对它无效；
    `sched_vm_resume` 不唤醒它。
  - `hypercall_test`：`HC_IO_REQ_DONE` 的角色、参数、非 COMPLETE、非等待态、成功后
    release；arch 钩子用测试桩记录回填值。
  - `data_abort_test`：转发路径改为显式接收 `struct vcpu *`；补 host 链接与桩，
    覆盖“已注册 region 不转发 / Service VM 不转发 / 发布失败 / 状态 CAS 失败释放 slot”。
- **QEMU dual SVM `mmio_fwd`**：
  - VM0 查 `HC_IO_REQ_PAGE(1)`，轮询 slot0；
  - VM1 读 `0x09010000`，期望 VM0 的 magic；VM1 写 `0xA5A5C3C3`，VM0 校验；
  - VM0 完成 `COMPLETE` 后重试 `HC_IO_REQ_DONE` 直到 `HC_OK`（有界），覆盖 CAS 前瞬态；
  - 两条请求都完成，VM1 打印 `read ok` / `write ok`；VM0 打印 handled 计数；
  - 两条 `SVM HVC: done`（0x0 / 0x100）。
  - “是否真的让出 pCPU”由 host `sched_test` 的离队断言证明；QEMU 只证明往返与唤醒正确。
- **回归**：`make host-test`、`make test`（27 组）、`make test-linux`、
  `check-arch-boundary`、x86 stub。
- 独立测试专家在待验 commit 上复跑并给出门禁原文。

## 风险与已知缺口

- 只转发 ISV=1 单寄存器；ISV=0/pair 仍 park。记缺口，等真实设备形态需要时再扩。
- 无超时：Service VM 不完成时，目标 vCPU 永远 `BLOCKED_IO`。Service VM 是受信组件，
  但仍记缺口；后续由 HSM/DM 的超时处理。
- SYSTEM_OFF 不清理 PENDING slot：目标 vCPU 被 stop 后，slot 可能留在 PENDING；
  DONE 会返回 EBUSY。记缺口，等 VM 生命周期切片处理。
- 远端回填直接写目标 vCPU 的保存帧；依赖 `BLOCKED_IO` 不在运行、状态 CAS 的
  release/acquire 顺序。host 测试不覆盖真实并发。
- IO 等待用 put 式保存，vGIC/vtimer 影子在唤醒后恢复；guest 定时器在等待期间不投递，
  deadline 过期会在 resume 时重新拉起。真机/长等待下需复验。
- 测试用 SVM 扮演 Service VM，不是真实 DM；Linux DM 接入后需复验 Normal 映射与
  通知路径。
