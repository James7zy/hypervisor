# OP-TEE 没有 guest 位时回 ENOSPC，不再和 pCPU 冲突共用 EBUSY：切片报告

> 日期：2026-12-15。OP-TEE 中介层（Jira HV-34，ARM，QEMU）。补 [DM TEE 客户端报告](2026-12-15-dm-tee-client.md)的已知缺口“`EBUSY` 有歧义”。设计见 [spec](../superpowers/specs/2026-12-15-tee-no-room-error.md)。

## 为什么要做

- `vm_arch_tee()` 在 OP-TEE 回 `ENOTAVAIL`（没有空的 guest 位）时返回 `VM_LC_EBUSY`；`vm_set_affinity` 在 pCPU 被 Service VM 或 real-time VM 占用时也返回 `VM_LC_EBUSY`。两者都变成 `HC_EBUSY`，DM 只能说“设置亲和失败”，用户分不清该换 pCPU 还是先停掉另一个 TEE 客户端。
- flash-g2 固件只有 2 个 guest 位，Service VM 已占一个，“没有空位”是实际会碰到的情况。

## 改了什么

| commit | 内容 |
|---|---|
| `3d15095a` | hypervisor：`HC_ENOSPC -6`、`VM_LC_ENOSPC (-6)`，ABI 1.14；arm64 `vm_arch_tee` 把 `ENOTAVAIL` 映射成 `VM_LC_ENOSPC`；`lc_to_hc` 为它单加一个 case。HSM：`HV_HSM_HC_ENOSPC` → `-ENOSPC`。DM：ENOSPC 时打印 `no room in OP-TEE for another guest`。8 个文件，+18/-9。 |
| `83122746` | host 测试：`hypercall_test`（408 条断言）、`vm_lifecycle_test`（508）、`vmmapi_test`（127）；SVM `hcall` 场景期望 1.14；`hypercall_test` 改为依赖 HSM 的头文件（Makefile）；两份 gate initramfs 重新 pin。8 个文件，+78/-18。 |

### 设计

- **沿用三段映射**：lifecycle 码 → hypercall 码 → errno，多加一个码。只有 arm64 `vm_arch_tee` 一处产生它；x86 的桩从不返回它，不改。
- **`lc_to_hc` 要单加 case**：它的 default 会把未知码吞成 `HC_EBUSY`。
- **HSM 要加映射**：否则 `hsm_errno` 把 -6 报成 `-EIO`。
- **pCPU 冲突仍是 EBUSY**；`vm_set_affinity` 最后才问 TEE、只在 OK 时提交，拒绝时不留半套状态。
- **DM**：`dm: vm<n> affinity <列表>: no room in OP-TEE for another guest`；EBUSY 和其他错误仍打印 strerror；两种情况都销毁 VM。
- **ENOTAVAIL 的含义**：OP-TEE 在 `virt_guest_created` 的任何失败上都回它（分配失败、没有空位）。实际上就是“没有空间”，但这是解读，OP-TEE 不保证。QEMU 的 secure log 证实了这一点：位满时 OP-TEE 打印的是 `configure_guest_prtn_mem:212 Can't allocate memory for TEE runtime context`。

```mermaid
sequenceDiagram
    participant DM as DM
    participant HSM as HSM
    participant HC as hypercall.c lc_to_hc
    participant LC as vm_set_affinity
    participant A as arm64 vm_arch_tee
    participant T as OP-TEE（2 个 guest 位都已占用）
    DM->>HSM: VM_SET_AFFINITY，带 TEE
    HSM->>HC: HC_VM_SET_AFFINITY
    HC->>LC: pCPU 校验通过
    LC->>A: vm_arch_tee(m, true)
    A->>T: VM_CREATED（VM2）
    T-->>A: ENOTAVAIL（Can't allocate memory for TEE runtime context）
    A-->>LC: VM_LC_ENOSPC，控制台 no room for VM2
    LC-->>HC: 什么都不提交
    HC-->>HSM: HC_ENOSPC（-6）
    HSM-->>DM: -ENOSPC
    Note over DM: dm: vm2 affinity 3,2: no room in OP-TEE for another guest，销毁 VM2，rc 1
```

### 设计模式

- 不新增结构：沿用已有的“lifecycle 码 → hypercall 码 → errno”映射链，多加一个码。

## 接口与 ABI 1.14

- hypervisor：`HC_VERSION` 1.14；新错误码 `HC_ENOSPC`（-6）：TEE 没有空位给另一个客户端。`HC_VM_SET_AFFINITY` 的 EBUSY 不再包括“TEE 没有空位”。
- HSM：`HV_HSM_HC_ENOSPC` → `-ENOSPC`；`HV_HSM_ABI_MINOR` 仍是 10（与 1.4、1.11–1.13 的先例一致，HSM minor 只跟它自己的 uapi 结构走），用户态看到的仍是 1.10。DM 不按这个 errno 做任何决定，只用来挑报错文字。
- 兼容性：旧 `hsm.ko` 配 1.14 的 hypervisor 把 -6 报成 `-EIO`，VM 照样被拒；新 `hsm.ko` 配旧 hypervisor 永远看不到 -6。
- 文档：[ADR-0035](../adr/0035-abi-v1-freeze.md) 加了 1.14 一条，并改正 1.13 一条里“没有空位回 EBUSY”的说法；[arch 钩子契约表](../reference/arch-hook-contract.md)与[当前架构](../reference/arm/current-architecture.md)同步。

## 验证

- **host 测试**（`83122746`）：
    - `hypercall_test`：TEE 满时回 `HC_ENOSPC`；一个带 PMU 的单 vCPU real-time 请求被这样拒绝时，affinity、vCPU 数、RT、PMU 都不提交；TEE 满而 pCPU 属于 Service VM 时仍是 `HC_EBUSY`，且不问 TEE；HSM 头文件里每个 HC 错误码都等于 hypervisor 的；ABI 1.14。
    - `vm_lifecycle_test`：同样的事在 lifecycle 层，`VM_LC_ENOSPC` 与 `VM_LC_EBUSY` 分开。
    - `vmmapi_test`：ENOSPC 时 `launch_create` 打印 `no room in OP-TEE for another guest`，EBUSY 时打印 errno 文字，两种都销毁 VM，下一次启动照常。
    - `make host-test` 共 95 行 PASS。
- **RED**：RED 提交 `99d22ad3` 在 develop `ff369f0d` 上（`hv-artifacts/teenoroom/red-all.txt`）：
    - `hypercall_test` 编译失败：`HV_HSM_HC_ENOSPC`、`HC_ENOSPC`、`VM_LC_ENOSPC` 未声明；
    - `vm_lifecycle_test` 编译失败：`VM_LC_ENOSPC` 未声明；
    - `vmmapi_test` 运行失败 1 条（127 条断言）：

```
FAIL tests/host/vmmapi_test.c:215: launch_says(&ctx, -ENOSPC, "dm: vm2 affinity 3,2: no room in OP-TEE for another guest\n") && last_cmd == HV_HSM_IOCTL_VM_DESTROY && ctx.ram == NULL
vmmapi FAIL (127 assertions)
```

- **变异**：审查者构造的 5 个变异都会被测到。
- **OP-TEE QEMU 环境**（TF-A + OP-TEE，NS-virtualization，flash-g2 两个 guest 位；脚本在仓库外，`optee.sum`）：

```
head 83122746 optee dm_tee_full rc=0 time=38s
head 83122746 optee dm_tee rc=0 time=48s
```

  - **新 case `dm_tee_full`**：`HV_GUEST=linux_tee_clients`，VM0 和 VM1 启动时占满两个位，VM2 的每次登记都失败。事先推算的计数与观察完全一致：
      - `[hv] optee: VM0 registered`、`VM1 registered` 各一次；
      - `HSM: vm0 affinity 3,2tee=-28 3,2=0:rt0 3,2tee=-28`（`hsm_test` 置位得 -ENOSPC，不带 TEE 的设置成功，再置位仍是 -28）；
      - `no room for VM2` 4 次（`hsm_test` 2 次、DM 2 次）；
      - `dm: vm2 affinity 3,2: no room in OP-TEE for another guest` 2 次，两次 DM 运行都是 rc=1；
      - 安全侧日志恰好是 `Added guest 1`、`Added guest 2`：没有泄漏，也没有重复释放；
      - OP-TEE 打印 `configure_guest_prtn_mem:212 Can't allocate memory for TEE runtime context` 4 次，印证了上面关于 ENOTAVAIL 的说明。
      - `optee-check.sh` 让 `dm_tee_full` 默认用 flash-g2.bin（仓库外的工具，审查 nit 3）。
  - **`dm_tee` 回归**：VM2 的 `Added guest 3` / `Removing guest 3` 顺序仍恰好是 `ARARARARARAR`。
  - initramfs-dmtee 用新的 `hsm.ko` 重建：`589cea95` → `daea88c7`（旧的留作 `.pre-nospc`）。
- **ENOSPC 只在 arm64 上实际走到**：它需要 OP-TEE。x86 由 host 测试覆盖。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/teenoroom/`（`sum`、各项 `*.log`，OP-TEE 两个 case 在 `optee-*.log`，镜像校验在 `pins.log`）。候选 `83122746`，8 项全部 rc=0：

```
head 83122746 make test-linux rc=0 time=350s
head 83122746 make host-test rc=0 time=27s
head 83122746 make test rc=0 time=806s
head 83122746 make test-x86 (svm) rc=0 time=109s
head 83122746 make X86=vmx test-x86 rc=0 time=112s
head 83122746 rk3588 build rc=0 time=5s
head 83122746 make test-x86-dm (svm) rc=0 time=101s
head 83122746 make X86=vmx test-x86-dm rc=0 time=53s
```

- **SVM `hcall`**：vm0 与 vm1 都报 `version 1.14`。
- **重建的 x86 `hsm.ko`**：svm 与 vmx 下都能加载（insmod rc 0）。
- **计数**（`test-linux` 日志，各一次运行，`brkchain` = `d535d075`）：

| 计数 | brkchain | 本片 |
|---|---|---|
| VM1 DM io_req | 60 | 60 |
| VM2 DM io_req / hsm 合计 | 1858 / 2128 | 1858 / 2123 |
| VM2 console 中断 | 1 | 1 |
| blk：kick / 注入中断 / guest 中断 / 写 | 131 / 112 / 80 / 24 | 126 / 112 / 82 / 27 |
| net：kick / 注入中断 | 9 / 16 | 9 / 16 |
| rng / i2c / gpio 中断 | 130 / 7 / 27 | 130 / 7 / 26 |
| vhost-net / vhost-vsock 中断 | 12 / 17 | 13 / 17 |

  - 只有抖动：本片没有改 virtio 路径，数据检查全部通过。

### gate 镜像

| 镜像 | 之前 | 之后 | 变化 |
|---|---|---|---|
| arm64 gate initramfs | `268d3c9c…` | `268c2e5c…` | `/hyper-dm`、`/hsm.ko` |
| x86 gate initramfs | `741fb80a…` | `34dd4d89…` | `bin/hyper-dm`、`lib/hsm.ko` |
| OP-TEE 环境的 initramfs-dmtee | `589cea95…` | `daea88c7…` | 新的 `hsm.ko` |

- develop 的旧 gate 镜像留作 `*.pre-nospcdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）；initramfs-dmtee 的旧版留作 `.pre-nospc`。

## 独立审查

一轮，结论 PASS，带 minor：

- 5 个变异都被测到。
- **minor 1**：ADR-0035 要记 1.14 并改正 1.13 一条里“没有空位回 EBUSY”的说法。本次文档提交完成。
- **minor 2（来源）**：x86 的 `hsm.ko` 用 gcc 13.3.0-6ubuntu2~24.04.2 重建，而内核是用 ~24.04.1 构建的。不能逐字节复现，但 vermagic 一致，能加载。
- **nit 3**：`optee-check.sh` 给 `dm_tee_full` 默认 flash-g2.bin，已在仓库外改好。
- **nit 4**：`vmmapi_test` 里 `launch_says` 在 dup 失败时的清理，接受。

## 流程

- **subagent 分派**：RED 测试专家、开发者、关卡②门禁、审查、文档（本文档）。

## 墙钟

- 06:23 上一片文档提交 `ff369f0d` 之后开始：
    - 06:32 RED 提交（`99d22ad3`）；
    - 06:35 GREEN 提交（`3d15095a`）并重建两份 `hsm.ko`；06:39 RED 重放为 `83122746`、换镜像、重新 pin；
    - OP-TEE 两个 case 约 06:40 到 06:42，关卡② 约 06:40 到 07:08；
    - 本文档约 07:12。总共约 50 分钟，在 spec 的半天时间盒内。

## 已知缺口

- **ENOSPC 只在 arm64 的 OP-TEE 环境里实际走到**；x86 只有 host 测试。
- **ENOTAVAIL 被解读为“没有空间”**：OP-TEE 对任何建 guest 失败都回它，这是解读，不是保证。
- **x86 `hsm.ko` 不能逐字节复现**（审查 minor 2）。
- **RK3588 没有验证**：板上没有刷 OP-TEE（由用户决定）。
