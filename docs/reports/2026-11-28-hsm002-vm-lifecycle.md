# HSM-002a VM query/pause/resume ioctl：切片报告

> 日期：2026-11-28。分支 `feature/hsm002-vm-lifecycle`，合入 `dev`。
> Linear [H-110](https://linear.app/jamestam/issue/H-110/hsm-002-vm-生命周期管理)（保持
> In Progress：静态模型没有 create/destroy/start/reset）。
> 设计：[spec](../superpowers/specs/2026-11-28-hsm002-vm-lifecycle-design.md)；
> 计划：[plan](../superpowers/plans/2026-11-28-hsm002-vm-lifecycle.md)。

## 交付

- **提交**
  - `d9cfb88`（唯一 test）：UAPI query/pause/resume、负路径（含未知 ioctl
    `ENOTTY`）、gate 精确块、initramfs pin 第 2 行；RED（模块只支持 version）。
  - `53256d9`（feat）：模块实现。
  - 本 doc 提交。
- **UAPI**：`struct hv_hsm_vm_query { vmid; flags; state; }`（16 B）、
  `HV_HSM_IOCTL_VM_QUERY/PAUSE/RESUME`、HC id/错误码/PAUSED 位。
- **模块**：query 把 `HC_VM_QUERY` 的 `x1` 回填到 `state`；pause/resume 转
  `HC_VM_PAUSE/RESUME`；`HC_*` → Linux errno；`flags != 0` → `-EINVAL`。
  HC 错误码是 64 位补码，`HC_EINVAL(-1)` 就是 `~0UL`，不设 SMCCC 哨兵特判。
- **测试**：version + query self；VM0 query peer、pause peer、PAUSED 位、重复
  pause/resume `EBUSY`、pause self `EINVAL`；VM1 pause peer `EPERM`；负路径
  `flags!=0` `EINVAL`、vmid 2 query `ENODEV`、pause vmid 2 在 VM0 `ENODEV` /
  VM1 `EPERM`（角色先于参数检查）。
- **gate**：每个 VM 的 `/hsm_test <vm>` 输出精确块：
  - VM0：version / query self / query peer / pause-resume / negative
  - VM1：version / query self / pause denied / negative

## 关卡①（架构师）

**APPROVE_WITH_CHANGES**。阻塞项：`flags`-MBZ、`ENODEV`、`EBUSY` 没有测试覆盖 →
已加入测试并进入 gate 的精确块。非阻塞项：`~0UL` 映射（实施中发现它与
`HC_EINVAL(-1)` 撞车，已改为直接有符号映射）；pause self 的断言显式覆盖；pin
更新移到重建之后；initramfs 重打包保留软链/mode；UAPI 注释更新为 HSM-001/002。

## 门禁

- `make hsm HSM_KERNEL_DIR=<tree>` exit 0；vermagic `6.12.103-hv+`。
- initramfs 重建并更新 pin 第 2 行；`make test-linux` exit 0：两个 VM 的精确块、
  `Linux XVM PASS`。
- 两次实现修复（均在 gate 中暴露）：
  1. `~0UL` 特判把 pause self 的 `EINVAL` 误映射成 `ENOSYS` → 删除特判；
  2. VM1 的 pause vmid 2 先被角色检查拒绝为 `EPERM`（不是 `ENODEV`）→ 测试按
     角色区分期望。
- 关卡②后恢复未知 ioctl 的 `ENOTTY` 检查（重写时丢失），重跑 gate 通过。
- `make test` 不受影响。

## 关卡②（独立测试专家）

结论 **APPROVE**（无阻塞）。在 `d9cfb88`/`53256d9` 上独立验证：

- `make hsm-clean`/`make hsm` exit 0；`hsm_test` 静态、stripped；vermagic
  `6.12.103-hv+`。
- initramfs sha 与 pin 第 2 行一致；包内 `hsm.ko`/`hsm_test` 与 clean 重建逐字节
  一致，`init` 与 repo 脚本一致；没有 stale initramfs。
- `make test-linux` exit 0；transcript 的 `GATE_5`/`GATE_9` 块分别是两个 VM 的
  精确输出；无 panic/`!VEC`。
- UAPI：`sizeof(struct hv_hsm_vm_query) == 16`，query `0xc0104801`、pause
  `0x40044802`、resume `0x40044803`、version `0x80044800`；HC id/错误码/PAUSED
  位与 `hypercall.h` 一致。
- query 的 `state` 来自 `res.a1`；`~0UL` 特判已移除；`hsm_errno` 映射 -1..-5；
  角色先于参数（VM1 任意 pause 先 `EPERM`，VM0 self `EINVAL`）；VM0
  pause→PAUSED→resume 后 VM1 仍能聚焦并跑完测试。

非阻塞：query self 在 self=0 时的弱断言（由 peer/VM1 覆盖）；resume 后 PAUSED
清零没有直接查询（设计已记录）；未知 ioctl `ENOTTY` 覆盖在重写中丢失 → 已恢复并
重跑 gate；VM0 暂停时 VM1 可能仍在 boot（低风险，spec 已记）。

## 已知缺口 / 风险

- 静态模型没有 create/destroy/start/reset、创建 vCPU、初始寄存器/亲和；H-110
  保持 In Progress，这些需要动态 VM 管理的大特性。
- 测试只查 pause 后的 PAUSED 位，不等 `EXEC_QUIESCED`；立即 resume，gate 之后对
  VM1 的聚焦隐含验证 resume。
- UAPI 的 HC id/错误码/PAUSED 位是复制常量，需与 `hypercall.h` 同步。
- gate 的精确多行块比单行更脆：任何杂散控制台行落在标记之间都会失败。
