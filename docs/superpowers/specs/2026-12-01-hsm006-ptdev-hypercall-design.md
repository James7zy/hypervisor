# HSM-006：直通中断配置下发（hypercall + HSM ioctl）

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-140](https://linear.app/jamestam/issue/H-140)，批次 HSM-Core（至 2026-12-21）。
> 依赖已合入的 HV-019/通用（`ptdev.c`）、HV-019/ARM（物理 GICD、HW=1）、ADR-0034（中性 ABI）。

## 问题

PTDEV 表只能由测试钩子（`svm_ptdev` 配置的 `0x8700FFFD` op 0/1）驱动；Service VM 没有正式入口，DM 无法下发
直通中断配置（ACRN `set_ptdev_intr_info` / `reset_ptdev_intr_info`）。

## 设计（本片）

- **两个 hypercall**（ADR-0034 的中性号段，只追加）：
  - `HC_PTDEV_ASSIGN` = `HC_NR(HC_MOD_IRQ, 4)`：a1 = 目标 vmid，a2 = 物理中断号，a3 = virq，a4 = flags
    （bit0 = 电平；其他位必须为 0）→ `ptdev_assign`。
  - `HC_PTDEV_RELEASE` = `HC_NR(HC_MOD_IRQ, 5)`：a1 = vmid，a2 = 物理中断号 → `ptdev_release`。
  - 只给 Service VM；参数按 u64 校验后再截断（vmid 位宽、物理号 < `IRQ_OWNER_MAX`、virq < `VIRQ_MAX`）；
    目标不存在 `HC_ENODEV`，其余失败 `HC_EINVAL`（被占用、arch 拒绝、表满、未绑定）。
  - 接口不带 GIC/APIC 语义：物理号是平台中断号，virq 是目标 VM 的线号；“只收 SPI”这类限制由 arch 的
    `vm_arch_ptdev_bind` 决定。
- **ABI 0.5 → 0.6**（新增调用；ADR-0022：minor 不承诺兼容，号码只增不改）。
- **HSM**：`HV_HSM_IOCTL_SET_PTDEV_INTR` / `RESET_PTDEV_INTR`，`struct hv_hsm_ptdev_intr {vmid, phys, virq, flags}`。
- **测试钩子收缩**：`svm_ptdev` 钩子删掉 op 0/1（assign/release），只留 op 2/3（触发物理 pending、读回物理状态）；
  irqinj 改用正式 hypercall——这就是“与 HV-019 直通场景联测”。
- 选用模式：沿用 hypercall 表 + 角色检查（ADR-0022）与 HSM ioctl 薄封装，不新增抽象。

```mermaid
sequenceDiagram
    participant D as DM / hsm_test（Service VM）
    participant M as HSM
    participant H as hypercall_dispatch
    participant P as ptdev（通用）
    participant A as arm64 bind
    D->>M: SET_PTDEV_INTR {vmid, phys, virq, flags}
    M->>H: HC_PTDEV_ASSIGN
    H->>P: ptdev_assign(vm, phys, virq, level)
    P->>A: vm_arch_ptdev_bind（只收 SPI，配物理 GICD）
    D->>M: RESET_PTDEV_INTR {vmid, phys}
    M->>H: HC_PTDEV_RELEASE → ptdev_release → unbind
```

## 不做

- 直通设备管理（MMIO 窗口、DMA、IOMMU）：HSM-009 / HV-027 / HV-028。
- MSI 直通。
- **设备级归属校验**（gate② major，架构师决定延后）：所有权表只记 EL2 启动时认领的号，
  没有“哪个设备属于哪个 VM”的记录，所以 Service VM 能把任何非 EL2 的 SPI（包括另一个 VM
  设备窗口的 SPI，如 VM1 virtio-mmio 的 56–63）绑走。Service VM 在 ACRN 模型里本就是受信的
  配置者；ACRN 的 `set_ptdev_intr_info` 要求设备已分给目标 VM，这一校验随 HSM-009（直通设备
  管理）一起落地。`hc_ptdev_assign` 处有 `ponytail:` 注释标出上限。
- DM 中断线的回收（`virq.c` 的 ponytail）：随 VM 重置（HV-027）或 DM 释放线时做。

## 验收

- host `hypercall_test`：角色（非 Service → EPERM）、参数校验（含过宽 vmid）、assign 后所有权表显示目标 VM、
  虚拟线被占时拒绝并回滚物理认领、错的 VM 释放被拒、Service VM 绑自己的线记为 SERVICE、release、重复 release。
- QEMU irqinj（`svm_ptdev`）：assign/release 走正式 hypercall，原有直通断言全部保持。
- Linux gate：`hsm_test 0 ptdev`——给 VM1 绑定物理 100 → virq 46（电平）成功；重复绑定与 PPI 23 被拒；
  解绑成功、重复解绑被拒；每步用 IRQ_OWNER 读回所有权表（绑定后 USER_VM/vmid 1，被拒的 23 与解绑后的 100
  为未分配）；版本 0.6。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿。
