# Service VM 内核策略：钉主线 LTS + 树外 HSM，不维护内核分支

> **Status:** Accepted。**日期:** 2026-11-29。**触发:** 是否要像 ACRN 的 `acrn-kernel`
> 一样维护自己的 Linux 分支。

## 背景

ACRN 维护 `acrn-kernel`（按 LTS 分支 + 配置 + 补丁），用于分发验证过的 Service VM
内核。但它的 **HSM 驱动本身已在主线**：本工程钉的 `linux-6.12.103` 里就有
`drivers/virt/acrn/`（`hsm.c`、`ioreq.c`、`irqfd.c`、`ioeventfd.c`、`vm.c`、`mm.c`，
Kconfig `ACRN_HSM`）。也就是说，维护内核分支不是 ACRN 架构的要求，而是发行/验证
与旧内核支持的工程选择。

本工程的 HSM 是树外模块（`guest/hsm/`），只依赖主线接口：
`arm_smccc_1_1_hvc`、misc 设备、`memremap`、kthread、ioctl。

## 决策

1. **不维护 Linux 分支**。Service VM 用主线 LTS（当前 6.12.x），固定版本并记录
   版本/配置；HSM 以树外模块构建（`make hsm HSM_KERNEL_DIR=...`）。
2. **只用主线接口**。模块不得依赖任何本地内核补丁；需要新能力时按顺序选择：
   用户态/virtio 方案 → 现有主线 API → 上游 RFC；本地补丁是最后手段。
3. **本地补丁的门槛**：只有当某个能力**无法**用上述方式表达时才考虑，且必须
   以 `patches/<kernel-version>/` 的 series 形式携带、写明移除条件（上游合入或
   替代方案落地）。当前为零补丁。
4. **复用 ACRN 的路径**：需要 ACRN 的内核侧能力（ioeventfd/irqfd/vm）时，从
   **主线** `drivers/virt/acrn/` 取参考或 vendoring，不从 `acrn-kernel` 取；
   DM 的 vendoring 仍按 ADR-0024 的清单。
5. 将来若要把 HSM 进主线，按 `drivers/virt/<name>/` 的形状收敛接口（misc 设备 +
   ioctl + hypercall），这是演化项，不作为里程碑前置。

## 备选与否决

- **维护内核分支（ACRN 模式）**：否决。单人项目的 rebase/CVE/配置验证成本远高于
  收益；我们的 ABI 全是标准 SMCCC + 主线驱动接口，没有需要改通用内核代码的理由。
- **把 HSM 直接放进内核树**：当前否决（需要随内核升级维护）；触发条件 = 上游化
  被接受，或出现必须用内核内部 API 的能力。

## 后果

- 内核升级 = 换 `HSM_KERNEL_DIR` 并重跑 `make hsm` + gate；HSM 源码不动。
- 树外模块的符号/结构变化要靠内核版本升级时暴露；固定 LTS 降低频率。
- `make test-linux` 的镜像由主线内核构建，和 Service VM 用同一套源码树，
  不存在「两套内核」问题。

```mermaid
flowchart LR
    LTS["主线 LTS 6.12.x<br/>(唯一内核源码树)"] --> HSM["guest/hsm 树外模块<br/>misc + ioctl + HVC"]
    LTS --> GUEST["用户 VM 内核镜像<br/>(同一份源码)"]
    HSM --> SV["Service VM"]
    ACRN["drivers/virt/acrn<br/>(主线已有)"] -.参考/必要时 vendoring.-> HSM
```
