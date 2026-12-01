# HV-045/通用 片 B：运行期生命周期 hypercall 与 lifeline

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-hv045-lifecycle-b.md)，决定见
> [ADR-0037 片 B 修订](../adr/0037-vm-lifecycle-state-machine.md)，设计见 [spec](../superpowers/specs/2026-12-02-hv045-lifecycle-b-design.md)。

## 做了什么

- `HC_VM_CREATE / START / RESET / DESTROY`（0x0103–0x0106，ABI 1.2），只给 Service VM，不能对自己。
- `HC_VM_QUERY` 追加 `[35:34]` 生命周期、`[39:36]` lifeline 事件、`[47:40]` 序号。
- guest 的 PSCI `SYSTEM_OFF` / `SYSTEM_RESET(2)` 发布 lifeline 事件并给 Service VM 打 upcall 脉冲。
- 复位丢弃 vCPU 正在等的 MMIO；`HC_IO_REQ_DONE` 在生命周期锁内。
- 调度器：暂停的 pCPU 在确认前保存仍在硬件上的该 VM 的 vCPU（RUNNING / RUNNABLE / BLOCKED_IO）。

## 怎么用（Service VM / DM 一侧）

```c
/* 收到 upcall 或定期：看 lifeline */
hvc(HC_VM_QUERY, 1, &w);
if (HC_VM_QUERY_EVENT_SEQ(w) != last_seq) {          /* 新事件 */
    last_seq = HC_VM_QUERY_EVENT_SEQ(w);
    if (HC_VM_QUERY_EVENT(w) == 2) {                  /* guest 请求重启 */
        /* 先排空该 VM 的 io 请求、拉低电平线、释放直通 */
        hvc(HC_VM_PAUSE, 1);
        do hvc(HC_VM_QUERY, 1, &w); while (!(w & HC_VM_QUERY_EXEC_QUIESCED));
        hvc(HC_VM_RESET, 1);
        hvc(HC_VM_START, 1);
    }
}
```

```mermaid
stateDiagram-v2
    [*] --> STARTED: 启动时 create + start
    STARTED --> STARTED: guest SYSTEM_RESET（vCPU 全 OFF，lifeline 事件）
    STARTED --> CREATED: HC_VM_RESET（已暂停且静默）
    CREATED --> STARTED: HC_VM_START（入队 + 踢核）
    CREATED --> EMPTY: HC_VM_DESTROY（arm64 在 HV-045/ARM 前 ENOSYS）
```

## 怎么排查

- `HC_VM_RESET` 一直 EBUSY：先 `HC_VM_PAUSE`，再等查询字的静默位（bit 33）。
- 复位后 guest 第一次访问转发的 MMIO 就停住：DM 在复位前没排空请求，槽位停在 COMPLETE。
- 复位后某条电平中断不来：DM 复位前没拉低这条线（virq 仍记着“已拉高”，没有上升沿）。
- 查询字里在线 vCPU 数很大：读者没对 `[31:17]` 加掩码。

## 为什么这样做

- 静默必须意味着“该 VM 的 vCPU 都在内存里”：关卡② 用 host 测试证明，暂停的踢核先被当成抢占时，驻留的 vCPU
  是 RUNNABLE，原来的代码不保存就确认了；之后在共享核上切走时的保存可能和复位同时写 vCPU。
- lifeline 只有一个消费者，计数字 + 脉冲足够；序号让消费者不漏也不重复处理。
