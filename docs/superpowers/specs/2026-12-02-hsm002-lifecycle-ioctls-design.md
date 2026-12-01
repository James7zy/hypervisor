# HSM-002（第二片）：VM 生命周期 ioctl —— 设计

> 2026-12-02。Linear [H-110](https://linear.app/jamestam/issue/H-110)（批次 DM-Core 动态部分）。第一片（query / pause / resume）
> 见 [2026-11-28 设计](2026-11-28-hsm002-vm-lifecycle-design.md)；hypervisor 侧见 [ADR-0037](../../adr/0037-vm-lifecycle-state-machine.md)
> 的片 B 修订与 HSM-002 修订。时间盒：DM-Core 动态部分（迭代 3–5，至 2027-01-03），本片一个会话。

## 目标

DM（及测试工具）经 `/dev/acrn_hsm` 创建、启动、重置、销毁 VM；HSM 与 hypervisor 的状态一致。

## 接口

| ioctl | 号 | hypercall | 常见返回 |
|---|---|---|---|
| `HV_HSM_IOCTL_VM_CREATE` | `_IOW('H', 18, unsigned int)` | `HC_VM_CREATE` 0x0103 | EINVAL 槽非空 / 自己；EBUSY 资源不足 |
| `HV_HSM_IOCTL_VM_START` | `_IOW('H', 19, unsigned int)` | `HC_VM_START` 0x0104 | EINVAL 非 CREATED |
| `HV_HSM_IOCTL_VM_RESET` | `_IOW('H', 20, unsigned int)` | `HC_VM_RESET` 0x0105 | EBUSY 未暂停静默 **或 io_req 消费者在服务它** |
| `HV_HSM_IOCTL_VM_DESTROY` | `_IOW('H', 21, unsigned int)` | `HC_VM_DESTROY` 0x0106 | 同上；EINVAL 自己 |

另：所有调用 EPERM（不是 Service VM）、ENODEV（无此 VM）、ENOSYS（hypervisor 早于 ABI 1.2）。查询字的生命周期与
lifeline 字段有 uapi 宏（`HV_HSM_VM_QUERY_LC / EVENT / EVENT_SEQ / ONLINE`）。

```mermaid
sequenceDiagram
    participant DM as DM（用户态）
    participant H as HSM
    participant HV as hypervisor（vm_lifecycle）
    DM->>H: IO_REQ_STOP（排空并停下消费者）
    DM->>H: VM_PAUSE，轮询 VM_QUERY 直到静默
    DM->>H: VM_DESTROY(1)
    H->>H: 消费者在服务 VM1？是 → EBUSY
    H->>HV: HC_VM_DESTROY(1)
    HV-->>H: 0（EMPTY）
    DM->>H: VM_CREATE(1)，装镜像（DM-002），VM_START(1)
```

## 决定

- **HSM 不保存 VM 对象**（选中）：hypervisor 的 `lc` 是唯一事实来源，ioctl 直接转发。**放弃**：ACRN 的 `acrn_vm`
  + ioreq client 列表——两份状态要同步；它在 ACRN 里承担的“销毁时拆掉 io_req 客户端”由下面的检查代替。
- **RESET / DESTROY 在消费者服务该 VM 时 EBUSY**（关卡② major）：持消费者锁检查；DM 先 STOP。
- **没有创建 vCPU / 设置寄存器的 ioctl**（收窄 H-110 的范围，ADR-0037 HSM-002 修订 3）：create 用槽位静态配置；
  运行期配置归 DM-004，镜像装载归 DM-002/ARM。
- 设计模式：沿用 HSM 已有的“ioctl → hypercall”转发（Adapter）；不引入新结构。

## 销毁之后

- Service VM 的对端 RAM 窗口在 VM0 自己的 Stage-2 里，destroy 后仍然有效；看到的是上一代 guest 的内存（清零是 HV-035）。
- 测试在 create 之后、start 之前经该窗口在入口写 `b .`，代替装载镜像。**真机缺口**：写入经 VM0 的别名，启动前需要
  D-cache 清到 PoC 并作废 I-cache（DM-002 做）；QEMU 不模拟缓存，看不出来。

## 验收

- Linux gate：VM1 拿 lifecycle 调用 EPERM；VM1 poweroff 后 VM0 看到 lifeline “off”，非法迁移被拒，消费者在服务时
  reset / destroy 被拒（EBUSY），停下消费者后 destroy、create、写 `b .`、start（online 1）、再暂停 destroy。
- 变体：去掉消费者检查的模块让 “destroy attached” 返回 0，gate 失败。
