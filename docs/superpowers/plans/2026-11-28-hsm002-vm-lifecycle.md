# HSM-002a 实施计划：VM query/pause/resume ioctl

> 设计见 [spec](2026-11-28-hsm002-vm-lifecycle-design.md)。分支
> `feature/hsm002-vm-lifecycle`，合入 `dev`。提交：1 test + 1 feat + 1 doc。

## 任务 1：测试先落（RED）

**文件**
- `guest/hsm/hsm_uapi.h`：新增 query 结构、三个 ioctl、HC id/错误码/PAUSED 位；
  更新头注释为 HSM-001/002。
- `guest/hsm/hsm_test.c`：扩展为 version + query self + 负路径 + 角色相关分支；
  输出块。
- `tests/run_linux_xvm_test.py`：每 VM 的 `/hsm_test` 断言从单行改为精确块。

**步骤**
1. UAPI：`struct hv_hsm_vm_query`、`_IOWR('H',1,...)`、`_IOW('H',2/3,unsigned int)`、
   `HV_HSM_HC_VM_*`、`HV_HSM_VM_QUERY_PAUSED`、`HV_HSM_HC_*` 错误码。
2. `hsm_test`：query self；负路径（flags!=0 → EINVAL、vmid 2 → ENODEV）；
   VM0 query peer/pause/PAUSED/重复 pause EBUSY/resume/重复 resume EBUSY/
   pause self EINVAL；VM1 pause peer EPERM；输出块；失败非零。
3. gate 断言精确块（VM0 5 行、VM1 4 行）。
4. 此时模块未支持新 ioctl：gate 里 query/pause 失败——RED。
5. 提交：`[tests][test] hsm: cover vm query and pause/resume ioctls`。

## 任务 2：模块实现（GREEN）

- `guest/hsm/hsm.c`：
  - `hsm_hvc(id, a1, &ret)`（`(s64)res.a0` 直接映射；`~0UL` 就是 `HC_EINVAL`，
    不能当 SMCCC 哨兵）+ `hsm_errno(rc)`；
  - `HV_HSM_IOCTL_VM_QUERY`：copy_from_user、flags MBZ、HVC `HC_VM_QUERY`、
    `state` 回填、copy_to_user；
  - `HV_HSM_IOCTL_VM_PAUSE`/`RESUME`：copy_from_user vmid、HVC、错误映射；
  - 保持 version 行为与 `.owner`。
- 提交：`[kernel][feat] hsm: add vm query and pause/resume ioctls`。

## 任务 3：构建、initramfs、gate

1. `make hsm HSM_KERNEL_DIR=...`；`modinfo -F vermagic` 仍匹配。
2. 解包当前 initramfs，替换 `hsm.ko`/`hsm_test`，保留 `init`（本片不改）；保留
   busybox 的相对软链与文件 mode；重打包；更新 pin 第 2 行。
3. `make test-linux`：期望 exit 0、两个 VM 的精确块、`Linux XVM PASS`。
4. 失败排查：HVC id/错误映射、PAUSED 位、pause/resume 时序；最多两次修复。

## 任务 4：独立验证

- 测试专家 subagent：独立构建、重建/核验 initramfs、跑 gate、核对输出块与错误路径、
   UAPI/hypercall 常量一致性；假阳性分析：PAUSED 位只证明 pause 设置，不证明
   quiesced；VM1 的 resume 由后续聚焦隐含。
- 关卡②：架构师 review；不通过修复后复验。

## 任务 5：文档与收尾

- 报告/devlog：`docs/reports|devlog/2026-11-28-hsm002-vm-lifecycle.md`。
- 提交：`[docs][docs] hsm002: design, plan, report and devlog`。
- 合入 `dev`；Linear H-110 评论：query/pause/resume 子集交付，create/destroy/
  start/reset 因静态模型仍是缺口，保持 In Progress。

## 完成判据

- `make hsm` 构建；pin 与新 initramfs 一致；
- `make test-linux` exit 0，两个 VM 的精确输出块；
- 独立验证通过；文档与 Linear 同步。
