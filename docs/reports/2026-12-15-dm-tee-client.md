# 设备模型启动的 VM 也能当 OP-TEE 客户端：切片报告

> 日期：2026-12-15。OP-TEE 中介层（Jira HV-34，ARM），[TEE 客户端 spec](../superpowers/specs/2026-12-11-arm-optee-clients.md) 的“不做”：“运行时（DM 创建 VM 时）指定 TEE 客户端”。设计见 [spec](../superpowers/specs/2026-12-15-dm-tee-client.md)。

## 为什么要做

- 中介层（`optee_med.c`）已经能让多个 VM 共用 OP-TEE，但客户端只有两种：Service VM，和静态配置里标了 `vm_config.arch.tee_client` 的 VM。
- DM 启动的 VM（VM2）只能沿用板级配置，DM 不能决定它要不要 TEE；DM 生成的 guest 设备树也没有 OP-TEE 节点，guest 的 Linux 不会去探测 OP-TEE。
- ACRN 在创建 VM 时用 `vm_flag`（`GUEST_FLAG_TEE`）按 VM 决定；这里对应的是 DM 在 start 之前给 CREATED VM 的 launch 设置。

## 改了什么

| commit | 内容 |
|---|---|
| `68161acd` | hypervisor：`HC_AFFINITY_TEE`、ABI 1.13；`vm_config.tee`；`vm_set_affinity` 多一个 `tee` 参数，最后问新钩子 `vm_arch_tee`；arm64 实现（`tee_register` 返回 OP-TEE 的结果），x86 拒绝。HSM uapi：`HV_HSM_AFFINITY_TEE`。DM：`--tee`、`vmctx.tee`、`guest_dt.tee`、`firmware/optee` 节点。14 个文件，+89/-20。 |
| `e8ee5bef` | host 测试：`hypercall_test`、`vm_lifecycle_test`、`vmmapi_test`、`guest_fdt_test`，共用假钩子加 `vm_arch_tee`；SVM `hcall` 场景期望 1.13；Linux gate 与 x86 DM gate 的 `--tee` 检查；两份 gate initramfs 重新 pin。11 个文件，+225/-14。 |

### 设计

- **ABI**：`HC_VM_SET_AFFINITY` 的 flags 加 `HC_AFFINITY_TEE`（`4`），uapi `HV_HSM_AFFINITY_TEE`（`0x4`）。只对 DM 启动、处于 CREATED 的 VM 有效；静态 VM 回 `EPERM`，非 CREATED 回 `EINVAL` 且不问 arch。
- **launch 配置**：`struct vm_config` 加通用字段 `bool tee`（挨着 `pmu`），记在 `launch_cfg[vmid]`，下一次 `VM_CREATE` 从板级配置重新拷贝时清零。
- **登记时机**：在 set-affinity（CREATED、lc 锁内），不在 `VM_START`。
    - 与静态 VM 在 `vm_arch_create` 登记同一个不变式：VM 开始运行前已经是客户端。
    - DM 已有的 set-affinity 失败路径负责报错并销毁 VM。
    - 放在 START 会和 affinity 的 `EBUSY` 混在一起。
- **`vm_set_affinity`**：先做自己的全部校验（状态、PMU、`affinity_check`），都过了、且请求带 TEE 或 VM 已经是客户端（`tee || m->config->tee`），才调 `vm_arch_tee(m, tee)`（2026-12-15 起改为只在标志变化时调用，`tee != m->config->tee`，见[host 测试报告](2026-12-15-tee-client-host-tests.md)）。arch 拒绝就是整个调用的结果，affinity、RT、PMU、TEE 一样都不提交。
- **arm64 `vm_arch_tee`**：
    - `BOARD_SMC_FIRMWARE == 0`：`on` 回 `EINVAL`，`off` 回 OK。
    - `on`：`tee_register` 发 `VM_CREATED`，OK 打印 `[hv] optee: VM<n> registered`；`ENOTAVAIL` 回 `EBUSY`；其他（Trusted OS 回 NOT_SUPPORTED 等）回 `EINVAL`。
    - `off`：不是 Service VM、也不是静态客户端时发 `VM_DESTROYED`，恒 OK。
- **复位与销毁**：`vm_tee_client()` 改为 `service || arch.tee_client || config->tee`，`vm_arch_reset`（先 `VM_DESTROYED` 再 `VM_CREATED`）与 `vm_arch_destroy`（`VM_DESTROYED`）原样适用；同一函数也决定 SMC 路由（`smc_route`），所以 VM2 的 TEE 调用从此经中介层转发。复位保留标志，销毁后重新 CREATE 忘掉标志。
- **x86**：`vm_arch_tee` 是 `on ? EINVAL : OK`，由 hypervisor 拒绝，DM 不拦。
- **DM**：`--tee` 必须配 `--cpu_affinity`，否则用法错误 rc 2；`launch_create` 把 `HV_HSM_AFFINITY_TEE` 与 RT、PMU 一起传给 `vm_set_affinity`，失败打印 `dm: vm<n> affinity <列表>: <错误>` 并销毁 VM；`guest_fdt_build` 在 `dt->tee` 时加 `firmware { optee { compatible = "linaro,optee-tz"; method = "smc"; }; }`，与静态 profile `linux_tee_clients` 的 DTS 节点相同。
- **HSM**：`hsm_main.c` 的 ioctl 28 原样透传 flags，不改。

```mermaid
sequenceDiagram
    participant DM as DM（hyper-dm）
    participant HSM as HSM
    participant HC as hypercall.c
    participant LC as vm_lifecycle.c
    participant A as arm64 vm.c
    participant T as OP-TEE
    Note over DM: hyper-dm --tee --cpu_affinity 3,2
    DM->>HSM: VM_CREATE
    HSM->>LC: vm_create，launch_cfg 拷自板级配置，tee 为假
    DM->>HSM: ioctl 28 VM_SET_AFFINITY，flags 带 HV_HSM_AFFINITY_TEE
    HSM->>HC: HC_VM_SET_AFFINITY，flags 原样
    HC->>LC: vm_set_affinity(m, pcpu, n, rt, pmu, tee)
    Note over LC: affinity_lock，lc_lock，CREATED 与 pCPU 校验先过
    LC->>A: vm_arch_tee(m, true)
    A->>T: VM_CREATED（VM2）
    T-->>A: OK，安全侧 Added guest 3
    A-->>LC: VM_LC_OK，控制台 [hv] optee: VM2 registered
    LC->>LC: 提交 affinity 与 launch_cfg.tee
    LC-->>DM: 0（拒绝时 EINVAL 或 EBUSY，DM 销毁 VM）
    Note over DM: 设备树加 firmware/optee，VM_START
    Note over DM,T: guest 复位
    LC->>A: vm_arch_reset，vm_tee_client() 为真
    A->>T: VM_DESTROYED，再 VM_CREATED
    Note over DM,T: guest 关机
    DM->>HSM: VM_DESTROY
    HSM->>LC: vm_destroy
    LC->>A: vm_arch_destroy
    A->>T: VM_DESTROYED，安全侧 Removing guest 3
```

### 设计模式

- **launch 设置的标志 + 模板方法式的 arch 钩子**：沿用 affinity、RT、PMU 的做法，一个 flag 位加一个 `launch_cfg` 字段，不新增 ioctl、不新增调用。`vm_set_affinity` 是模板：通用代码做全部校验、决定提交与否，只把“这个 VM 能不能当 TEE 客户端”这一步交给 arch（`vm_arch_tee`），arm64 与 x86 各自作答。与 `vm_arch_pmu_ok` 同一形态，只是这一步有副作用（登记），所以放在最后，拒绝时不留下任何状态。
- 没有用新的 Strategy 或表驱动：只有一个 TEE（OP-TEE）、一个调用点，已有的钩子表就够。

## 接口与 ABI 1.13

- hypervisor：`HC_VERSION` 1.13（`HC_VERSION_MINOR` 注释：“1.13: VM_SET_AFFINITY's TEE flag”）；`HC_AFFINITY_TEE 4ULL`，清掉表示不再是客户端；`EINVAL` 新增“没有 TEE”，`EBUSY` 新增“TEE 没有空位”。
- HSM：`HV_HSM_AFFINITY_TEE 0x4U`；`HV_HSM_ABI_MINOR` 仍是 10，用户态看到的版本仍是 1.10。旧 hypervisor 对未知 flag 回 `EINVAL`，DM 在设置 affinity 时就知道，不会静默忽略。
- 内部：`vm_set_affinity(m, pcpu, n, rt, pmu, tee)`；新钩子 `int vm_arch_tee(struct vm *m, bool on)`，持 `m->lc_lock`（与 `affinity_lock`）调用。
- DM：`--tee`（用法行 `[--cpu_affinity PCPU,PCPU... [--tee] [--rtvm [--pmu] [--pt DEV]]]`）。
- 文档：[ADR-0035](../adr/0035-abi-v1-freeze.md) 补了 1.12、1.13 的修订，[arch 钩子契约表](../reference/arch-hook-contract.md) 加了 `vm_arch_tee` 一行。

## 验证

- **host 测试**（`e8ee5bef`）：
    - `hypercall_test`：TEE flag 生效、未知位仍拒绝、arch 的拒绝原样传出且不提交、pCPU 检查先于 arch、静态 VM 与已启动的 VM 不问 arch、CREATE 清掉标志、板级配置不被改动、ABI 1.13。
    - `vm_lifecycle_test`：假钩子像中介层一样记客户端，数登记与注销的次数：置位、清位、已启动时拒绝、复位保留、销毁后重新 CREATE 忘掉。
    - `vmmapi_test`：`launch_create` 原样传 TEE flag；被拒时销毁 VM。
    - `guest_fdt_test`：有 `tee` 时 `firmware/optee` 与 TEE 客户端 DTS 逐节点相同，没有时没有这个节点。
- **RED**：RED 提交 `8e94bc68`（feat 之后重放为 `e8ee5bef`，测试内容相同，只差两个 pin）在 develop `74d5971d` 上：
    - 编译失败：`hypercall_test` 里 `HC_AFFINITY_TEE` 未声明、`struct vm_config` 没有 `tee`；`vm_lifecycle_test` 调 `vm_set_affinity` 参数过多；`vmmapi_test` 与 `guest_fdt_test` 里 `struct guest_dt` 没有 `tee`。
    - 只补接口的桩（声明与空实现）上运行失败：

| 测试 | RED（桩） | `e8ee5bef` |
|---|---|---|
| hypercall | 13 个失败（402 条断言） | PASS 402 |
| vm_lifecycle | 11 个失败（505） | PASS 505 |
| vmmapi | 2 个失败（123） | PASS 123 |
| guest_fdt | 2 个失败（104） | PASS 107 |

  - guest_fdt 的断言数随实现变化（104 → 107），测试本身没有改。`make host-test` 在 `e8ee5bef` 上共 95 行 PASS。
- **变异**（每个都由审查者确认会让 host 测试失败）：
    - `vm_set_affinity` 去掉 `|| m->config->tee`（清位不再注销）；
    - 不论前面的校验结果都调 `vm_arch_tee`；
    - 不把 `tee` 存进 `launch_cfg`；
    - DM 不传 TEE flag；
    - 设备树里写 `method "hvc"`；
    - 不论 `tee` 都加 OP-TEE 节点；
    - hypercall 丢掉 TEE 位。
- **OP-TEE QEMU 环境，新 case `dm_tee`**：TF-A v2.12 + OP-TEE 4.4（NS-virtualization，按 2 个 guest 构建），脚本在仓库外（`optee-check.sh <wt> dm_tee flash-g2.bin`）。Service VM 里先确认 `hyper-dm --tee` 不带 `--cpu_affinity` 时用法错误、rc 2（`=== DMTEE usage rc=2 ===`），再连续两次 `hyper-dm --tee --cpu_affinity 3,2` 启动 VM2，下面每一行各出现两次：
    - `[hv] optee: VM2 registered`
    - `[vm2] optee: initialized driver`
    - `6 test cases of which 0 failed`（xtest regression 1001–1006，40 个子项）
    - `DMTEE VM2 XTEST rc=0`
    - `dm: vm2 destroyed`
    - 安全侧日志 `Added guest 3`、`Removing guest 3` 各两次。OP-TEE 只为 2 个 guest 构建（Service VM 占一个），第二次能再登记，说明第一次销毁确实释放了 guest 分区。
- **gate 新增检查**：
    - `test-linux`：`--tee` 不带 `--cpu_affinity` 退出 rc 2；普通 QEMU（没有 OP-TEE）上 `--cpu_affinity 3,2 --tee` 打印 `dm: vm2 affinity 3,2: Invalid argument`，rc 1。
    - `test-x86-dm`（svm 与 vmx）：`--cpu_affinity 5,4 --tee` 被 `EINVAL` 拒绝，VM2 被销毁。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `12b9c84f41c4…d14f` → `2c2b7acc859ed87e1f089ffb5006f4564cdaf90d9bc2c5d5c4de4cb441ea77a7` | 只换 `/hyper-dm`（`e363e5dc…`） |
| x86 | `9a18de374aec…620b` → `90d245d4db73d2775a9dd1f55f45d77003d8f38c1454a1c1176068639d476e67` | 只换 `bin/hyper-dm`（`c473550e…`） |

- develop 的旧镜像留作 `*.pre-teedm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。
- 每项门禁前都按 pin 校验镜像，日志里全部 OK（`pins.log`）。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/dmtee/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`）。候选 `e8ee5bef`，9 项全部 rc=0：

```
head e8ee5bef optee-check dm_tee flash-g2.bin rc=0 time=57s
head e8ee5bef make test-linux rc=0 time=354s
head e8ee5bef make host-test rc=0 time=7s
head e8ee5bef make test rc=0 time=806s
head e8ee5bef make test-x86 (svm) rc=0 time=110s
head e8ee5bef make X86=vmx test-x86 rc=0 time=112s
head e8ee5bef rk3588 build rc=0 time=13s
head e8ee5bef make test-x86-dm (svm) rc=0 time=96s
head e8ee5bef make X86=vmx test-x86-dm rc=0 time=49s
```

- **RK3588 没有验证**：板上没有刷 OP-TEE，这是用户的决定；`rk3588 build` 只证明能编译。

## 独立审查

一轮，结论 PASS，只有 minor，全部记成已知缺口（见下），不改代码。确认成立的几点：

- **锁顺序**：先 `affinity_lock` 再 `lc_lock`；中介层在 lc 锁下不加锁读 `clients[]` 的前提仍然成立。
- **拒绝不提交任何东西**：arch 拒绝时 affinity、RT、PMU、TEE 都保持原样。
- **重复置位幂等**：`clients[]` 里已有就短路，不发第二次 SMC。
- **错误映射**：`BOARD_SMC_FIRMWARE == 0` 或 NOT_SUPPORTED 回 `EINVAL`，`ENOTAVAIL` 回 `EBUSY`；DM 在被拒时销毁 VM。

## 流程

- **subagent 分派**：RED 测试专家、开发者、关卡②门禁、审查、文档（本文档）。
- RED 提交在 feat 之前，合入形状是 feat `68161acd` 在 test `e8ee5bef` 之前，test 由 `8e94bc68` 在 feat 之上重放并补上两个 pin。

## 墙钟

- 00:43 上一片（keeper）的文档提交 `74d5971d` 之后开始：
    - 01:04 RED 提交（`8e94bc68`）；
    - 01:11 GREEN 提交（`68161acd`），01:13 RED 重放为 `e8ee5bef`、换镜像、重新 pin；
    - 关卡② 约 01:15 到 01:41；
    - 本文档约 01:45。总共约 65 分钟，在 spec 的 1 天时间盒内。

## 已知缺口

- ~~**`off` 分支与复位时真实的重新登记没有测试**：host 测试用假钩子只数调用次数，DM 也从不清标志；arm64 `vm_arch_tee` 的 `off` 漏掉注销会无声泄漏 OP-TEE 分区。~~ 已解决，见 [复位与撤销报告](2026-12-15-tee-client-edges.md)。
- **`vm_tee_client()` 与 `--tee` 的解析没有 host 测试**：由 `dm_tee` QEMU case 与 Linux 门禁的用法检查覆盖。（2026-12-15 补：`--tee` 传给 affinity 的标志位已由 `vmmapi_test` 的 `test_tee_launch` 钉住；`main()` 里的用法检查和解析、arm64 的 `vm_tee_client()` 仍只有 QEMU 覆盖，见[host 测试报告](2026-12-15-tee-client-host-tests.md)。）
- ~~**重复置位会再打一次 `registered`**：不发 SMC，但控制台多一行，日志计数时要注意。~~ 已解决：`vm_set_affinity` 只在标志变化时问 arch，重复置位不再进入 `tee_register`，见[host 测试报告](2026-12-15-tee-client-host-tests.md)。
- **SMC 在全局 `affinity_lock` 下**：OP-TEE 建分区期间，其他 pCPU 的 Service VM 超级调用会在 EL2 自旋；real-time pCPU 不受影响，接受。
- ~~**客户端期间不得 UNSET_MEMSEG 它的 RAM**：OP-TEE 持有的共享内存物理地址会活到 `VM_DESTROYED`。今天唯一的运行时 UNSET 是 ivshmem BAR 移动，页仍共享且有后备，没有实际暴露。~~ 已解决：STARTED 的客户端，碰到其 RAM 窗口的 `HC_VM_MEM_REGION` 回 `HC_EBUSY`，中介层也只收 RAM 窗口内的地址，见 [RAM 守卫报告](2026-12-15-tee-client-ram-pinned.md)。
- ~~**`EBUSY` 有歧义**：OP-TEE 没有空位与 pCPU 冲突都回 `EBUSY`（没有 `HC_ENOMEM`），DM 区分不了。~~ 已解决：没有空位回 `HC_ENOSPC`（ABI 1.14），见[没有空位报告](2026-12-15-tee-no-room-error.md)。
- **RK3588 没有验证**：板上没有刷 OP-TEE（用户的决定）。
