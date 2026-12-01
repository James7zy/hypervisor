# HSM-006：直通中断配置下发

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-hsm006-ptdev-hypercall.md)。

## 做了什么

- 两个只给 Service VM 的 hypercall：`HC_PTDEV_ASSIGN(vmid, phys, virq, flags)`（`0x0404`，flags bit0 = 电平）与
  `HC_PTDEV_RELEASE(vmid, phys)`（`0x0405`），直接落到已有的 `ptdev_assign` / `ptdev_release`。ABI 0.6。
- HSM：`SET_PTDEV_INTR` / `RESET_PTDEV_INTR`，参数 `struct hv_hsm_ptdev_intr {vmid, phys, virq, flags}`。
- `svm_ptdev` 测试钩子只剩“触发物理 pending”和“读回物理状态”，绑定/解绑改走正式 hypercall。

## 怎么用（DM 侧）

```c
struct hv_hsm_ptdev_intr p = { .vmid = 1, .phys = 100, .virq = 46,
                               .flags = HV_HSM_PTDEV_LEVEL };
ioctl(fd, HV_HSM_IOCTL_SET_PTDEV_INTR, &p);    /* 绑定 */
/* … VM1 运行，物理 100 以电平方式投到它的线 46 … */
ioctl(fd, HV_HSM_IOCTL_RESET_PTDEV_INTR, &p);  /* 解绑：只看 vmid 与 phys */
```

```mermaid
flowchart LR
    DM[DM / hsm_test] -->|ioctl| HSM
    HSM -->|HVC 0x87000404/5| HC[hypercall_dispatch<br/>角色 + 参数校验]
    HC --> PT[ptdev 表<br/>所有权 + virq 认领]
    PT --> ARM[vm_arch_ptdev_bind/unbind<br/>物理 GICD]
```

## 怎么排查

- `EINVAL`：物理号已被认领（EL2 自用、已绑定）、不是 SPI（arm64 只收 SPI）、目标 VM 的线已被 vuart/DM/upcall
  占用、表满（16 项），或 flags 带了未定义位。用 `HV_HSM_IOCTL_IRQ_OWNER` 看物理号当前属主——失败的绑定会回滚，
  属主保持“未分配”。
- `ENODEV`：目标 vmid 不存在。`EPERM`：调用者不是 Service VM。
- 解绑返回 `EINVAL`：该物理号没绑定，或绑定在别的 VM 上（vmid 必须对得上）。

## 为什么这样做

- 形状照 ACRN 的 `set_ptdev_intr_info` / `reset_ptdev_intr_info`，但接口不带 GIC/APIC 语义（ADR-0034）：
  “只收 SPI”这类限制留在 arch 的 bind 里。
- 已知上限：还没有设备级归属，Service VM 能绑任何非 EL2 的 SPI（包括别的 VM 设备窗口的）。ACRN 要求设备
  先分给目标 VM；这里随 HSM-009 补，代码处有 `ponytail:`。
