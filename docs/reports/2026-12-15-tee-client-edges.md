# OP-TEE 客户端的复位与撤销：对真 OP-TEE 验证，切片报告

> 日期：2026-12-15。OP-TEE 中介层（Jira HV-34，ARM，QEMU）。补[上一片报告](2026-12-15-dm-tee-client.md)的缺口：“`off` 分支与复位时真实的重新登记没有测试”。设计见 [spec](../superpowers/specs/2026-12-15-tee-client-edges.md)。这一片只加验证，没有 feat 提交。

## 为什么要做

- 上一片审查的 medium 缺口：两条路径会改 OP-TEE 的 guest 分区，却没有任何测试真正跑到 OP-TEE。
    - **复位**：arm64 `vm_arch_reset` 先 `optee_vm_destroyed`，再 `tee_register`。
    - **撤销**：`vm_arch_tee(m, false)` 的 off 分支发 `VM_DESTROYED`。
- host 测试用假钩子，只数调用次数；DM 也从不清标志。哪次回归丢掉了注销，每次复位或撤销都会无声泄漏一个分区。flash-g2 固件只有 2 个 guest 位，Service VM 已占一个，下一个客户端就会登记失败。

## 改了什么

| commit | 内容 |
|---|---|
| `2af119c4` | `hsm_test` 的 affinity 规格加 `tee` 后缀；pCPU 列表读到第一个非数字字符就停；其他后缀回 `-EINVAL`，不发调用。1 个文件，+9/-5。 |

- 仓库外：OP-TEE QEMU case `dm_tee`（`optee-check.sh <wt> dm_tee flash-g2.bin`）加复位一轮、撤销一段和顺序检查；Service VM initramfs 换了脚本与新的 `hsm_test`。不改内核和固件。

## 测了什么、怎么测

- **复位**：每次 DM 运行里 VM2 跑完 xtest 后 `reboot -f`，DM 走已有的 guest 复位路径（`dm: vm2 reset by the guest`），重启后的 VM2 再跑一次 xtest，然后关机。
    - VM2 靠 `/boot2` 判断自己是第二次启动：Service VM 看到 `dm: vm2 started` 后，往 ramdisk 文件末尾追加一个只含 `/boot2` 的小 cpio；DM 复位时重新加载 ramdisk，重启后的 VM2 就能读到。
    - 不用 virtio-blk：OP-TEE 环境内核的 virtio-blk 是模块，没有编。
- **撤销**：Service VM 里 `hsm_test affinity 2 3,2tee 3,2 3,2tee`（置位、清位、再置位），然后销毁 VM2。
- **为什么用 `hsm_test` 而不写 SVM case**：没有哪个 SVM profile 带 post-launched VM，要写就得在 `vm_configs.c` 里新加板级配置，那是 hypervisor 代码；`hsm_test` 已经在 Service VM 的镜像里，只加一个后缀。

```mermaid
sequenceDiagram
    participant S as Service VM 脚本
    participant DM as DM
    participant HV as hypervisor
    participant T as OP-TEE（安全侧日志）
    S->>HV: hsm_test affinity 2 3,2tee
    HV->>T: VM_CREATED（A）
    S->>HV: 3,2（清位，vm_arch_tee off）
    HV->>T: VM_DESTROYED（R）
    S->>HV: 3,2tee
    HV->>T: VM_CREATED（A），销毁 VM2 时 R
    loop 两次 DM 运行
        DM->>HV: --tee --cpu_affinity 3,2
        HV->>T: A
        Note over S: dm: vm2 started 后往 ramdisk 追加 /boot2
        Note over DM: VM2 xtest，reboot -f
        DM->>HV: VM_RESET（vm_arch_reset）
        HV->>T: R，再 A
        Note over DM: VM2 读到 /boot2，xtest，关机
        DM->>HV: VM_DESTROY
        HV->>T: R
    end
```

### 起决定作用的检查

- 安全侧日志里，`Added guest 1`（Service VM）之后，VM2 的 `Added guest 3` / `Removing guest 3` 必须恰好是 `ARARARARARAR`（撤销一段 4 个，每次 DM 运行 4 个）。
- spec 原先想用“撤销后再置位成功”证明分区已释放，这不成立：中介层还把 VM 当客户端时（`clients[]` 里有它），置位直接回 OK，不发 SMC。所以第二次置位成功、`registered` 的行数、返回码、xtest 都证明不了注销发生过，只有安全侧的顺序能。

### 变异

在 develop 的 hypervisor 上各改一处，跑同一个 `dm_tee`（日志在 OP-TEE 环境目录的 `evidence-dmtee-edges-mutant-*`）：

| 变异 | 安全侧顺序 | 结果 |
|---|---|---|
| 撤销路径不注销（`off` 不发 `VM_DESTROYED`） | `ARARARARAR` | FAIL |
| 复位路径不注销（`vm_arch_reset` 不发 `VM_DESTROYED`） | `ARARARAR` | FAIL |

- 两个变异下 `registered` 仍是 6 行、`hsm_test` 三个规格仍都返回 0、`XTEST rc=0` 仍是 4 次：只有顺序检查抓到。

## 证据

### 关卡②

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/teeedge/`（`sum`、各项 `*.log`，第一个候选的 `optee-dm_tee.f6713ac4.log`，解析对比在 `parse-harness/`）：

```
head f6713ac4 optee-check dm_tee flash-g2.bin rc=0 time=43s
head f6713ac4 make host-test rc=0 time=41s
head f6713ac4 make hsm HSM_KERNEL_DIR=linux-6.12.103 rc=0 time=3s
head 2af119c4 make hsm HSM_KERNEL_DIR=linux-6.12.103 rc=0 time=1s
head 2af119c4 aarch64 gcc -Wall -Wextra hsm_test.c rc=0 warnings=0
head 2af119c4 parse harness: 15 gate specs identical to 337c0f44; 3,2te 3,x 3,2rttee = -22 no ioctl
head 2af119c4 optee-check dm_tee flash-g2.bin rc=0 time=43s
```

- 只改了 `hsm_test.c`，不进 `make test` / `test-linux` 的 hypervisor 与 DM：没有跑全量门禁，gate 镜像不换（spec 的验收条件）。

### `dm_tee` 在 `2af119c4` 上

| 标记 | 次数 |
|---|---|
| `dm: vm2 reset by the guest` | 2 |
| `XTEST rc=0` | 4（每次 DM 运行的第 1、2 次启动） |
| `6 test cases of which 0 failed` | 4 |
| `[hv] optee: VM2 registered` | 6（撤销一段 2，每次 DM 运行 2） |
| `DMTEE boot2 marker run` | 2 |

- `HSM: vm0 affinity 3,2tee=0:rt0 3,2=0:rt0 3,2tee=0:rt0`。
- 安全侧：`Added guest 1`，之后 `ARARARARARAR`。

## `hsm_test` 的改动

- `tee` 后缀发 `HV_HSM_AFFINITY_TEE`，与 `rt` 发 `HV_HSM_AFFINITY_RT` 相同。
- pCPU 列表读到第一个非数字字符就停。以前除 `rt` 以外的后缀都会被当成更多 pCPU 解析。
- 其他后缀（`3,2te`、`3,x`、`3,2rttee`）打印 `SPEC=-22`，不发 ioctl。这是审查第 1 条：在 `f6713ac4` 上，打错的后缀会被悄悄当成普通 affinity 发出去。
- 门禁用到的 15 个规格，解析结果与 `337c0f44` 逐字节相同（`parse-harness/`）。

## 独立审查

| 轮 | 结论 | 意见与处理 |
|---|---|---|
| 1（`f6713ac4`） | PASS，带 minor | ① 打错的后缀被当成普通 affinity 发出 → 其他后缀回 `-EINVAL`、不发；② 仓库外脚本的 boot2 标记行 → 修正；两条都改了，amend 成 `2af119c4` |
| 2（`2af119c4`） | PASS | 无新意见 |

- 接受、不改的 nit：
    - `hsm_test.c:484-485` 的嵌套条件表达式按 C-EP-05 应加括号；保留，跟周围的写法一致，也不让已经跑完的门禁失效。
    - 仓库外脚本里标记行接在 `;` 后面打印，不是 `&&`。

## 流程

- **subagent 分派**：RED（测试与变异）、关卡②门禁两轮（`f6713ac4`、`2af119c4`）、审查两轮、文档（本文档）。

## 墙钟

- 01:47 上一片文档提交 `337c0f44` 之后开始：
    - 约 02:00 变异两次 FAIL、develop 上 PASS，02:01 测试提交 `f6713ac4`；
    - 关卡②第一轮约 02:02 到 02:06；
    - 02:07 审查修正 amend 为 `2af119c4`，关卡②第二轮约 02:09 到 02:11；
    - 本文档约 02:13。总共约 27 分钟，在 spec 的半天时间盒内。

## 已知缺口

- **`optee-run.sh` 的日志名只按 case 区分，不按槽位**：同一个 case 不能并行跑，否则会互相覆盖日志。
- **pin 住的 gate 镜像里还是旧的 `hsm_test`**：只在格式错误的规格上不同，没有门禁用到它们。
- **缺一个标记仍要等满 1800 s**，结论里才点出缺的是哪一个。
- **RK3588 没有验证**：板上没有刷 OP-TEE（由用户决定）。
