# OP-TEE：设备模型启动的 VM 也能当 TEE 客户端

> 日期：2026-12-15。Jira HV-34（OP-TEE 中介层，ARM）。[TEE 客户端 spec](2026-12-11-arm-optee-clients.md) 的“不做”：“运行时（DM 创建 VM 时）指定 TEE 客户端：目前只能在静态配置里标。”时间盒 1 天；到期没做完的部分记成已知缺口。

## 背景

- 中介层（`optee_med.c`）已经能让多个 VM 共用 OP-TEE：Service VM 总是客户端，其他 VM 由静态配置 `vm_config.arch.tee_client` 标记。VM 创建、复位、销毁时由 `vm.c` 发 OP-TEE 的 VM_CREATED / VM_DESTROYED。
- 设备模型启动的 VM（post-launched，例如 VM2）只能沿用静态配置，DM 不能决定它要不要 TEE；DM 生成的 guest 设备树也没有 OP-TEE 节点，guest 的 Linux 不会去探测 OP-TEE。
- ACRN 在创建 VM 时用 `vm_flag`（`GUEST_FLAG_TEE`、`GUEST_FLAG_SECURE_WORLD_ENABLED`）决定 VM 是否用 TEE。

## 设计

- **ABI**：沿用 ABI 1.12 加 PMU 的做法，在 `VM_SET_AFFINITY` 的 flags 里加 `HV_HSM_AFFINITY_TEE`（hypercall `HC_AFFINITY_TEE`），只对 DM 启动、处于 CREATED 的 VM 有效。
    - 平台没有 OP-TEE（`BOARD_SMC_FIRMWARE == 0`）或 hypervisor 太旧：`EINVAL`。
    - 记在 `launch_cfg[vmid].tee`；`vm_tee_client()` 认它。下一次 `VM_CREATE` 跟其他 launch 设置一起复位。
- **登记**：VM 第一次成为 TEE 客户端时（设置标志成功后，或 VM_START 时，由 RED/GREEN 选一个并写明理由）发 VM_CREATED；OP-TEE 没有空位（`ENOTAVAIL`）时报错给 DM，不静默。复位和销毁沿用现有路径（`vm_arch_reset`、`vm_arch_destroy`）。标志被清掉或 VM 重新 CREATE 时，若已登记，先 VM_DESTROYED。
- **DM**：新选项 `--tee`。设置 affinity 时带上 `HV_HSM_AFFINITY_TEE`；在 guest 设备树里加 `firmware { optee { compatible = "linaro,optee-tz"; method = "smc"; }; }`（与静态 profile `linux_tee_clients` 的 DTS 节点相同）。
- **x86**：没有 OP-TEE，DM 拒绝 `--tee`（或 hypervisor 回 `EINVAL`），不改 x86 路径。

## 设计模式

- 沿用 launch 设置（affinity、RT、PMU）的做法：一个标志位加 `launch_cfg` 字段，不新增 ioctl，不新增抽象层。

## 不做

- 运行时给 Service VM 或静态 VM 改 TEE 属性。
- 在 VM 之间分配 OP-TEE 线程（沿用现状）。
- RK3588 上的验证（未刷 OP-TEE）。

## 验收

1. **host 测试**：hypercall 参数校验（未知 flag、无 OP-TEE 平台、非 CREATED、静态 VM）；`vm_tee_client()` 对 launch 标志的判断；复位、重新 CREATE 时登记和注销的次数；DM 设备树里有 / 没有 OP-TEE 节点；`--tee` 的解析。
2. **OP-TEE QEMU 环境**（`hv-artifacts/remote-gate/optee-check.sh` 新加一个 case）：Service VM 的 Linux 用 `hyper-dm --tee` 启动 VM2，VM2 的 Linux 探测到 OP-TEE（`optee: initialized driver`），并跑一段 xtest（至少 regression 1001 一类基本用例）通过；控制台有 `[hv] optee: VM<n> registered`。VM2 关机后 DM 正常退出，OP-TEE 侧该 VM 被注销。
3. **全量门禁**：逐项单独跑，日志放进本片自己的目录；另加 `test-x86-dm`（svm、vmx）。DM 变了，两份 gate 镜像换 DM 并重新 pin。

## RED 之后补定（测试提交 e8ee5bef 锁定）

- **ABI**：`HC_AFFINITY_TEE 4`、`HV_HSM_AFFINITY_TEE 0x4`，ABI 升到 1.13；hsm_main.c 原样透传 flags，不改。
- **launch 配置**：`struct vm_config` 加通用字段 `bool tee`（挨着 `pmu`），下一次 `VM_CREATE` 清零。
- **生命周期**：`vm_set_affinity(m, pcpu, n, rt, pmu, tee)`；新 arch 钩子 `int vm_arch_tee(struct vm *m, bool on)`（模板方法：通用代码做全部校验，最后一步问 arch），在 affinity 锁与 lc 锁内、其他检查都过后调用。`on`：OK / EINVAL（无 TEE：x86、`BOARD_SMC_FIRMWARE==0`、Trusted OS 回 NOT_SUPPORTED 等）/ EBUSY（OP-TEE ENOTAVAIL）；`off` 注销并恒 OK。拒绝时请求的任何部分都不提交。静态 VM 回 EPERM，非 CREATED 回 EINVAL 且不问 arch。
- **登记时机**：在 set-affinity（CREATED 状态、lc 锁内），不在 VM_START。理由：与静态 VM 在 `vm_arch_create` 登记同一不变式；DM 已有的 set-affinity 失败路径负责报错并销毁 VM；放在 START 会和 affinity 的 EBUSY 混在一起。
- **复位 / 销毁**：复位保留标志，arm64 `vm_arch_reset` 经 `vm_tee_client()`（改为 `service || arch.tee_client || config->tee`）重新登记；销毁照旧注销，重新 CREATE 忘掉标志；在 CREATED 上清标志即注销。
- **x86**：`vm_arch_tee` 桩 `on ? EINVAL : OK`，由 hypervisor 拒绝，DM 不拦。
- **DM**：`--tee` 必须配 `--cpu_affinity`，否则用法错误 rc 2；`vmctx.tee`、`guest_dt.tee`；设备树加 `firmware { optee { compatible = "linaro,optee-tz"; method = "smc"; }; }`。
- **已知缺口**：容量不足与 pCPU 冲突都回 EBUSY（无 HC_ENOMEM），DM 区分不了；`vm_tee_client()` 与 `--tee` 解析无 host 测试，由 `dm_tee` QEMU case 与 Linux 门禁用法检查覆盖；arm64 `vm_arch_tee` 的 `off` 分支与复位时的真实重新登记没有任何测试覆盖（host 测试用假钩子只数调用次数，DM 也从不清标志），`off` 漏掉注销会无声泄漏 OP-TEE 分区。
- **OP-TEE QEMU case**：`optee-check.sh <wt> dm_tee flash-g2.bin`；镜像由 `hv-artifacts/optee/dmtee-build.sh` 构建（hsm.ko 针对 linux-out 的副本，Service VM initramfs e47d5a45…）。
- **审查补记**：
  - 重复置位走 `clients[]` 短路、不发 SMC，但控制台仍会再打一次 `registered`。这是接受的行为，日志计数时要注意。
  - VM_CREATED 的 SMC 现在同时持有全局 `affinity_lock`。OP-TEE 建分区期间，其他 pCPU 的 Service VM 超级调用会在 EL2 自旋，real-time pCPU 不受影响，接受。
  - DM 启动的 TEE 客户端在作为客户端期间，其 RAM 不得 UNSET_MEMSEG：OP-TEE 持有的共享内存物理地址会活到 VM_DESTROYED。今天唯一的运行时 UNSET 是 ivshmem BAR 移动，页仍共享且有后备，所以没有实际暴露。
