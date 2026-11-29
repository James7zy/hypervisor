# HSM-005a：虚拟中断注入 hypercall 与 HSM 接口

> **Status:** 设计（关卡①）。日期 2026-11-29。归属
> [H-141](https://linear.app/jamestam/issue/H-141/hsm-005-中断注入接口)。
> 前置：HV-017 的 `vgic_inject_spi`（含远程 kick/reload）与 HV-025b 的 Service VM
> 转发模型。

## 目标

Service VM 通过 hypercall 向目标 VM 注入一个虚拟 SPI（INTID 32..1019），HSM 模块
提供对应 ioctl。注入走既有 `vgic_inject_spi`：影子发布 + 必要时 kick 目标 pCPU，
不新增中断路径。

| 能力 | hypercall | 语义 |
|---|---|---|
| 注入 SPI | `HC_VM_INJECT_IRQ` | a1=vmid，a2=INTID；投递到目标的 vCPU0 |

## 约束

- 仅 Service VM 可调用（表项 role）。
- `intid` 必须是 SPI（32..1019，且 < 目标 vGIC 的 1024）；SGI/PPI 拒绝。
- 目标 VM 必须 online（至少一个 vCPU 非 OFF），否则 `HC_ENODEV`。
- 只投递到目标的 **vCPU0**：当前静态绑核下每个 VM 的控制面中断都送 vCPU0
  （vuart 同款约束）。按 vCPU 选目标留到第一个需要的设备。
- 固定 Group-1、软件 HW=0、优先级 0xA0（与 vuart SPI 一致）；guest 未 enable/
  未 unmasks 时中断停在 LR 里 pending，不丢失。
- 不排队：同一 INTID 连续注入会合并（Level 语义由 guest 的 EOI 决定）。

### 非目标

- MSI/MSI-X、ITS/LPI、按 vCPU 路由、亲和设置。
- 注入计数/统计（HV-022 的 `spi++` 已在 `vgic_inject_spi` 内）。

## ABI

```c
#define HC_MOD_IRQ       4
#define HC_VM_INJECT_IRQ HC_ID(HC_MOD_IRQ, 0)   /* a1=vmid a2=intid */
```

- 返回：`HC_OK` / `HC_EPERM`（非 Service）/ `HC_EINVAL`（INTID 非法）/
  `HC_ENODEV`（目标不存在或 off）。
- HSM ioctl：`HV_HSM_IOCTL_INJECT_IRQ`（`_IOW`，struct {vmid, intid}）。

## 设计

- generic 层 `hc_vm_inject_irq` → arch hook `vm_arch_inject_irq(target, intid)`
  （`include/vm.h`），arm64 实现调用 `vgic_inject_spi(&target->vcpu[0], intid)`；
  x86 stub 返回 `VM_MEM_EINVAL` 同款错误码（复用 `VM_MEM_*` 或新增
  `VM_IRQ_EINVAL`，实现时二选一并在注释写明）。
- 复用既有模式：与 `vcpu_arch_inject_irq`（vuart 的 SPI 入口）同一条 vGIC 路径，
  不新增状态。

## 测试

- host：`hypercall_test` 覆盖 role、INTID 边界（31/32/1019/1020）、目标 off。
- `make test`：新增 SVM 场景 `irq-inject`：VM0 通过 HVC 注入 INTID 40 到 VM1；
  VM1 在 GICR enable 40 并装 IRQ handler，计数后打印 `SVM: vm1 irq 40 count=1`；
  VM0 打印 `SVM: vm0 inject done`。负例：VM0 注入 INTID 15 → HVC 返回
  `HC_EINVAL`，打印 `SVM: vm0 inject sgi rejected`。
- Linux gate 不新增用例（避免再动 initramfs）。

## 风险

- 目标 vCPU0 正在别的 pCPU 上运行时，注入走远程 kick；已有路径在 H-179 后
  有 10/10 的 gate 覆盖。
- 固定优先级 0xA0 与 guest IPRIORITYR 不一致的问题同 H-179 记录（未读取 guest
  优先级），触发条件：出现依赖 guest 优先级的注入场景。

## 验证

- `make host-test`、`make test`（含新场景）、独立复核。
