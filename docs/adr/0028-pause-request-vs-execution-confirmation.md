# 暂停的三种语义：请求、执行确认、资源静止

> **Status:** Accepted。**Milestone:** HV-004 第二刀（2026-11-09 设计；2026-11-27 补充
> [ADR-0023](0023-vm-pause-is-a-scheduling-predicate.md)）。

## 背景

ADR-0023 把 `HC_VM_PAUSE` 定为「调度判据 + 异步生效」：置 `bool paused`，对 RUNNING 的
vCPU 发 kick，hypercall 返回不保证目标已离开硬件。方向正确，但留下了三个随后暴露的问题：

1. `bool` 没有代次：快速 pause→resume→pause 无法区分旧 ack 与新请求。
2. 只 kick RUNNING 的 vCPU：漏掉 OFF/BLOCKED/ON_PENDING 与空队列的 affinity pCPU；共享核
   运行另一 VM 时，`cur_vcpu` 也不在目标 VM 上。
3. 消费者无法判断「本轮请求是否已在所有目标 pCPU 生效」，只能猜一个延迟。

本 ADR 把这些补成可观察的**执行确认**，但明确不扩成资源静止。

## Decision

1. **三种语义分开，ABI 不混用**：
   - **请求**（bit32）：`HC_VM_PAUSE` 成功 = 请求已线性化，不保证目标已停。
   - **执行确认**（bit33 `EXEC_QUIESCED`）：所有目标 affinity pCPU 都已过本轮调度安全点，
     本轮不会再有目标 guest 指令执行。**仅此而已。**
   - **资源静止**：RAM/页表/DMA/设备/TLB 可安全回收——**不是本 ABI 的承诺**。将来 destroy
     必须另立统一生命周期排他协议。
2. **packed 代次状态**：每 VM 一个自然对齐的 atomic u64
   `pause_state = epoch << 1 | paused`。PAUSE 对未暂停值一次性 strong CAS 到 `s+3`
   （下一代 + paused）；RESUME CAS 清低位、保留代次。CAS(acq_rel) 是线性化点；失败返回
   `HC_EBUSY`；代次耗尽明确拒绝，不回绕复用。
3. **每 affinity pCPU 一个 ack**：`pause_ack[NR_CPUS]` 保存**完整 state**，只由本核调度
   循环 release-store。确认集合来自静态配置的全部不同 affinity pCPU，不由 online/RUNNING/
   队列状态推导。未启动/失败核不被偷偷移除，保持未完成。RESUME 不对远端清 ack；旧 ack
   自然不匹配新代。
4. **kick 全 affinity 核**：PAUSE 对每个不同 affinity pCPU 发 kick，包括 OFF secondary、
   BLOCKED、ON_PENDING、空队列。共享核上的 kick 处理检查「本核任一相关 VM 待确认」，
   不只看当前 owner。
5. **无 timer 空闲核也必须确认**：睡眠判据包含待确认代次；最后一次检查到 WFI 之间保持
   `PSTATE.I=1`；kick 发布顺序为请求发布 → `dsb ish` → SGI 写；WFI（执行或跳过）后
   `daifclr #2; isb; daifset #2`，再清 idle 窗口回安全点。首次 guest 运行前由初始化写点
   建立 EL2 物理 IRQ 路由（HCR `IMO/FMO/AMO`），不依赖 guest 运行留下的 HCR 值。
6. **QUERY 双读**：acquire 读 state → acquire 读全部所需 ack → acquire 再读 state。两次
   state 相同、paused=1 且全部 ack 匹配才置 bit33；变化时保守返回 bit33=0。bit33=1 蕴含
   bit32=1；低位 online 计数仍是独立派生，不承诺整字原子快照。
7. **ABI 0.2**：`HC_VERSION` 0.2 表示支持确认位；保留旧 ID/字段/操作语义。新消费者应拒绝
   无 bit33 的版本。
8. **RESUME 立即撤销**：清 paused 后，新 QUERY 在同一稳定观察中 bit33=0；可取消未完成
   确认。恢复 RUNNABLE/ON_PENDING 的入队规则，BLOCKED 不伪唤醒。
9. **不持锁进入 guest/idle/等待远端 ack**；ack 只在调度安全点发布，不在 IRQ handler 里
   先确认再返回。
   2026-12-28 补：ack 之前的次序是保存 → `cur_vcpu = NULL` → ack，这个 pCPU 从此不持有目标 VM 的 vCPU（[ADR-0037](0037-vm-lifecycle-state-machine.md) 规则 6 的修订）。
   bit33 的承诺不变，仍只是执行确认。

```mermaid
sequenceDiagram
    participant S as Service VM
    participant H as pause/query + VM 状态
    participant R as 运行中的目标 pCPU
    participant I as 空闲无 timer 的 affinity pCPU
    S->>H: HC_VM_PAUSE
    H->>H: CAS 发布下一代 pause_state
    H->>R: kick
    H->>I: kick（全 affinity，不只看 RUNNING）
    H-->>S: HC_OK（请求已接受，未必静止）
    R->>R: 安全点排除 entry，保存，cur_vcpu = NULL，无条件入队
    R->>H: release ack(本代)
    I->>I: 睡眠判据见待确认，或 kick 结束 WFI；放手（cur_vcpu = NULL）
    I->>H: release ack(本代)
    S->>H: HC_VM_QUERY（有界轮询）
    H-->>S: bit32=1, bit33=1（稳定同代、全部 ack）
    Note over S,I: 目标不执行 guest 指令；资源/DMA/TLB 仍未静止
    S->>H: HC_VM_RESUME
    H->>H: CAS 清 paused，保留代次
    S->>H: 再次 QUERY
    H-->>S: bit32=0, bit33=0（旧 ack 不匹配新代）
```

## Considered Options

- **只加 bool 完成位（否决）**：没有代次，旧 ack 可被新代复用。
- **同步 QUIESCE hypercall 等待远端（否决）**：需要远端会合等待，违反不持锁/不忙等；
  消费者用现有 QUERY 有界轮询就够。
- **确认 = 扫描没有 RUNNING（否决）**：漏掉尚未完成的 guest-entry 路径和 OFF secondary。
- **确认 = 资源静止（否决）**：执行确认不排空 IRQ 发布者、不清 live LR、不做运行期
  TLBI/VMID 失效；把它当回收许可会破坏正确性。

## Consequences

- `EXEC_QUIESCED` 不是租约：并发 RESUME 可立即撤销；需要更强生命周期保证的消费者不能
  据此释放 RAM 或复用 VMID。
- ADR-0023 的「`bool paused` / 只 kick RUNNING」表述被本 ADR 取代；其「暂停是调度判据、
  异步生效、不造 `enum vm_state`」的方向仍然有效。
- 验证边界：host 确定性交错测试覆盖代次、ack、entry 门与 QUERY 双读；`make test` 的
  `hcall` 场景在 `svm_dual` 上观察 bit33（含从未 CPU_ON 的 OFF secondary 经空闲核 ack）
  以及 RESUME 后 bit33 清除。外部 QMP 物理进度 oracle 已接入 `make test`：`svm_dual`
  （专用 pCPU）与 `svm_xvm2`（2x2-on-2 共享核）各跑三轮，读目标真实 backing PA 证明
  HOLD 期间目标计数冻结而 Service 计数持续增长、恢复后目标继续；两个变体分别让目标的
  每次推进来自虚拟定时器唤醒、以及让目标 CPU_ON 自己的 secondary 后两个 vCPU 计数都
  必须冻结。场景 3 的功能冒烟（两个 Service vCPU、暂停/恢复与重复拒绝）在 `svm_xvm2`
  上跑三轮。**尚未完成**：场景 3 的确定性 CPU_ON/pause 竞态由 host 交错测试承担，
  QEMU 侧不重复证明。
- 代次耗尽、CAS 输家与迟到旧 ack 的硬件路径由 host 交错矩阵覆盖；QEMU 不声称穷尽并发。
