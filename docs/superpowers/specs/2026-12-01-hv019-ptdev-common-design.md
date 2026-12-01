# HV-019/通用：直通中断表（PTDEV）

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-228](https://linear.app/jamestam/issue/H-228)（父票 HV-019 / H-142）。模型见
> [ADR-0033](../../adr/0033-generic-virq-core.md)；整体设计与前置阶段见
> [2026-11-29-hv019-ptdev-design.md](2026-11-29-hv019-ptdev-design.md)（其“阶段二”的通用部分由本片落地，
> 物理 GICD 配置、HW=1 放置、测试触发器仍归 HV-019/ARM，H-236）。批次 HV-Interrupt-IO（时间盒至 2026-12-21）。

## 问题

ADR-0033 之后，virq 核心已经有“线”和 `VIRQ_SRC_PTDEV` 这个来源，但没有任何东西把一个物理中断
绑定到某个 VM 的 virq 上：没有表，没有 assign/release，物理中断到达后无处可查，guest EOI 后也
不知道该放开哪个物理源。HSM-006（直通配置下发）被它阻塞。

另有 virq 核心关卡②留下的缺口：**未认领的线接受任意来源**，Service VM 可以在直通认领前后往同一
条线注入，`virq_pulse` 还在锁外读线状态。

## 设计（本片）

参照 ACRN `ptirq_*`（`assign.c` / `ptdev.c`）的分层，只取 INTx 那一半（无 MSI）：

- **表**：`common/irq/ptdev.c`，`PTDEV_MAX` = 16 项、线性查找、一把 `ptdev_lock`。每项
  `{ vm, phys, virt, level, active }`。16 项远超 QEMU/RK3588 首批直通需要；超过时改成按物理号索引
  （`ponytail:` 注释写明）。
- **`ptdev_assign(m, phys, virt, level)`**：物理号经 XL-004 所有权表认领（Service VM 记
  `INTID_OWNER_SERVICE`，其他记 `USER_VM`），virq 线以 `VIRQ_SRC_PTDEV` 认领；任一步失败则撤销已做的
  一步并返回 -1。物理控制器的配置不在这里（H-236 的 arch 钩子）。
- **`ptdev_release(m, phys)`**：只能由绑定它的 VM 释放；在 `ptdev_lock` 内摘表项、释放 virq 线
  （同时拉低）、释放物理所有权（所有权表没有自己的锁，运行期的认领与释放都由 `ptdev_lock` 串行化）。
  与之竞争的 `ptdev_irq` 要么看不到表项，要么投到一条 PTDEV 已不拥有的线上被拒绝——virq 核心
  **不让 PTDEV 的脉冲认领**未认领的线。active 的源**不**在释放时放开：没有绑定的电平源若仍拉高
  会形成中断风暴，静默它归物理配置（H-236），同 ACRN 移除映射时屏蔽引脚。
- **`ptdev_irq(phys)`**（arch 的物理中断分发调用，返回是否已接管）：
  - 边沿：`virq_pulse`。
  - 电平：标 `active`，先拉低再拉高线（`virq_set_level` 低→高）。“先拉低”的原因：硬件链接的架构
    （ARM HW=1）里 guest 的 deactivate 直接释放物理源，arch 看不到 EOI；物理线能再次到达本身就说明
    上一次已被 EOI。软件屏蔽的架构（x86 IOAPIC）在 EOI 前物理线被屏蔽，不会再到达，拉低是空操作。
- **EOI 转发**：`virq_eoi` 对 PTDEV 拥有的电平线不做重采样（设备是否仍拉高只有物理线知道），而是
  拉低线并调 `ptdev_eoi(m, virt)`：清 `active`，再调新的 arch 钩子 `vm_arch_ptdev_eoi(m, phys)`
  放开物理源（x86：解除 IOAPIC 屏蔽，同 ACRN `ptirq_intx_ack`；ARM：空——HW 链接已 deactivate，
  且 HW=1 的线 ARM 根本不会报 EOI）。
- **收紧未认领的线**：`virq_pulse` 在锁内认领——未认领的线由第一个脉冲的来源（PTDEV 除外，它只经
  `ptdev_assign` 认领）认领为边沿线，之后只接受同一来源。认领持续到 VM 生命周期结束（DM 没有释放
  接口，`ponytail:` 注释写明，HSM-006 的线管理或 VM 重置时补）。DM（`HC_VM_INJECT_IRQ`）用过的线 PTDEV 不能再认领，反之亦然；锁外读线状态的
  窗口随之消失。认领前先确认 arch 能路由，不留下不可投递的认领。
- **所有权表**：`intid_owner_release(phys, owner, vmid)`，只释放完全匹配的认领。
- 边界：`ptdev.c` 调用所有权表（`intid_owner_*`），与 `hypercall.c` 一样加 gic-terms 临时豁免，
  归 XL-010（所有权表改中性物理号时一起去掉）。

选用模式：Observer 的最小形态（ADR-0033：`virq_eoi` 是 arch → 通用的单一回调，这里在通用层内部
再转给 PTDEV，不建订阅表）；Bridge（编译期 `vm_arch_ptdev_eoi`）。放弃按物理号的 1024 项数组
（RAM 与 EOI 反查成本，对 16 个以内的绑定不值）。

```mermaid
sequenceDiagram
    participant H as HSM-006（以后）
    participant P as ptdev
    participant O as intid_owner
    participant C as virq 核心
    participant A as arch
    H->>P: ptdev_assign(vm, phys, virt, level)
    P->>O: claim(phys)
    P->>C: virq_claim(virt, PTDEV, level)
    A->>P: ptdev_irq(phys)（物理中断到达）
    P->>C: virq_set_level(virt, 低) → (高)
    C->>A: route + vcpu_arch_virq_raise
    A->>C: virq_eoi(virt)（软件 EOI 的架构）
    C->>P: ptdev_eoi(virt)：线拉低
    P->>A: vm_arch_ptdev_eoi(phys)：放开物理源
```

## 不做

- 物理控制器配置（enable/priority/路由）、HW=1 放置、`flags` 带物理号、测试触发器、QEMU 场景：
  H-236。本片 `vcpu_arch_virq_raise` 的 `flags` 仍为 0。
- assign/release 的 hypercall：HSM-006。
- ARM 在 EOI 时调用 `virq_eoi`（HW=0 电平线的重采样）：树内没有 HW=0 的电平源；第一个出现时
  （DM 模拟的电平设备）再接。直通线走 HW=1，不需要它。
- MSI、PPI 直通、一个物理源绑到多个 virq。
- `ptdev_assign` 接受 1024 以下任何未被认领的物理号（包括 SGI/PPI 与 1020–1023）。HSM-006 把它开放给
  Service VM 之前，arch 的物理配置钩子或 hypercall 必须拒绝非 SPI 号。（关卡②评审 M4）
- 绑定释放时的物理源静默（屏蔽/禁用）：H-236 的物理配置钩子。

## 验收

- host `ptdev_test`：assign 的各类拒绝（物理号已被占、virq 线已被占、表满、越界）与失败回滚；
  电平：到达 → 投递一次、线保持、重复到达先拉低再投；EOI → 线拉低、`vm_arch_ptdev_eoi` 收到正确
  物理号；边沿每次都投；release 只能由绑定 VM 做、之后到达不再投递且两边所有权都放开、active 时也不放开物理源、
  与释放竞争的 PTDEV 脉冲不会重新认领线；到达后线保持拉高（再拉高不投递）。
- host `virq_test`：首个脉冲认领、其他来源被拒、PTDEV 不能认领 DM 用过的线、不可路由的线不被认领。
- host `intid_owner_test`：release 只放开完全匹配的认领。
- `make host-test`、`make test`（含 `test-x86-stub`）全绿；`make test-linux` 回归（console 改走
  “首个脉冲认领”后的路径不变，vuart 本就先认领）。
