# DM-004/通用：post-launched VM 与 Service VM 提供的 guest RAM —— 设计

> 2026-12-02。Linear [H-239](https://linear.app/jamestam/issue/H-239)（父票 DM-004 / H-126，批次 DM-Core 动态部分）。
> 决定见 [ADR-0038](../../adr/0038-dm-launched-vm-ram-from-service-vm.md)（关卡①评审 approve with changes，已并入）。

## 目标

DM 为运行期创建的 VM 分配 guest RAM，经 HSM 登记给 hypervisor；VM 看到正确大小的内存。

## 分片

| 片 | 内容 | 估计 |
|---|---|---|
| A（hypervisor） | `load_order` 与 post-launched 槽位；Linux profile 加 VM2（pCPU2/3、128 MB 窗口）；VM0 768 MB；`MEM_REGION` 接受 CREATED、post-launched 窗口检查、EMPTY EINVAL | 约 1 天 |
| B（HSM + DM） | `HV_HSM_IOCTL_SET_MEMSEG`（固定页、按段映射、全有或全无、销毁后解除固定）；DM `vm_setup_memory` 分配并登记；薄生命周期封装；gate 两轮“DM 创建 VM2 并看到魔数” | 约 2 天 |

```mermaid
sequenceDiagram
    participant DM as DM（VM0 用户态）
    participant H as HSM
    participant HV as hypervisor
    participant G as VM2
    DM->>H: VM_CREATE(2)
    H->>HV: HC_VM_CREATE：Stage-2 无 RAM（post-launched）
    DM->>DM: mmap 128 MB，入口写测试代码
    DM->>H: SET_MEMSEG{2, ipa 0x40000000, va, 128 MB}（片 B）
    H->>H: pin_user_pages(FOLL_LONGTERM)
    H->>HV: HC_VM_MEM_REGION MAP（按段，CREATED 允许，窗口内）
    DM->>H: VM_START(2)
    G->>G: 把魔数写到 RAM 最后 8 字节
    DM->>DM: 在自己的缓冲区看到魔数
```

## 片 A 验收

- host：`stage2_build`（post-launched 建表无 RAM、自检坚持 0、对端拒绝）、`hypercall`（CREATED 直接映射、窗口内外、
  EMPTY EINVAL、STARTED 未暂停 EBUSY）。
- Linux gate：`vm_list` 有 `2 2-3 halted`；VM0 的 MemTotal 在 600–768 MB；原有各步不变。

## 片 B 验收

- Linux gate：`/hyper-dm --vmid 2 --launch-test` 两轮“创建、128 MB 映射、VM2 把魔数写进 RAM 最后 8 字节、DM 在自己缓冲区
  看到、暂停静默、销毁”，第二轮证明记录与表页都已释放；之后 `vm_list` 里 VM2 回到 `halted`（EMPTY）。
- host：`vmmapi_test` 把最小 guest 的 9 条指令逐字与 GNU as 的输出比较。
