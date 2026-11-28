# HV-023b 实施计划：MMIO 未命中转发与 IO 等待/唤醒

> 设计见 [spec](2026-11-28-hv023b-mmio-forward-design.md)。分支
> `feature/hv023b-mmio-forward`，合入 `dev`。提交顺序：test（RED）→ feat（GREEN）→
> docs（spec/plan/report/devlog，合为 1 个 doc 提交）。

## 任务 1：测试先落（RED）

**文件**
- `tests/host/vcpu_state_test.c`：新状态/事件加入合法边与非法矩阵。
- `tests/host/vcpu_state_race_test.c`：新状态的竞态覆盖。
- `tests/host/sched_test.c`：`sched_wake_io` 用例；`sched_wake`/resume 不碰 `BLOCKED_IO`。
- `tests/host/hypercall_test.c`：`HC_IO_REQ_DONE` 用例；版本 0.3→0.4；arch 钩子测试桩。
- `tests/host/pause_confirmation_test.c`：pause 循环扩展到 `VCPU_BLOCKED_IO`，断言
  resume 既不唤醒也不丢失；arch 钩子测试桩。
- `tests/host/data_abort_test.c`：`struct vcpu` 包装；新增不转发/转发失败用例。
- `tests/svm/cases/mmio_fwd.c`（新）：dual SVM 端到端。
- `tests/svm/expect/mmio_fwd.txt`（新）。
- `tests/svm/cases/hcall.c` / `expect/hcall.txt`：版本 0.4。
- `hypervisor/include/hypercall.h`：`HC_IO_REQ_DONE` 常量（测试需要）。
- `Makefile`：`SVM_CASES` 加 `mmio_fwd`；`svm-mmio_fwd.elf` 加 `-mgeneral-regs-only`；
  新增 `test-qemu-mmio-fwd` 并加入 `test`；`HOST_ABORT_SRCS` 加
  `io_req.c`/`vcpu_state.c`/`vm.c` 与头文件依赖。

**步骤**
1. vcpu_state 测试：`RUNNING --BLOCK_IO--> BLOCKED_IO`、`BLOCKED_IO --WAKE_IO--> RUNNABLE`；
   `BLOCKED_IO` 对 `WAKE`/`BLOCK`/`PICK`/`LOAD` 全拒绝；`BLOCKED --WAKE_IO-->` 拒绝。
2. sched 测试：把一个 vCPU 置 `BLOCKED_IO`，`sched_wake_io` 后为 `RUNNABLE` 且入队/kick；
   `sched_wake` 对它无效；`sched_vm_resume` 不唤醒它。使用现有 fake arch 桩。
3. hypercall 测试：构造目标 vCPU `BLOCKED_IO` + slot `COMPLETE`，`HC_IO_REQ_DONE`
   成功并 release；非 Service VM `HC_EPERM`；非 COMPLETE / 非等待态 `HC_EBUSY`；
   a1 非法/自身/未知 `HC_ENODEV`，a2 越界 `HC_EINVAL`；arch 钩子桩记录回填值。
4. data_abort 测试：把 `arch_regs` 包进 `struct vcpu`（owner/id/state=RUNNING），
   传 `&v, &v.regs`；覆盖已注册 region 不转发、Service VM 不转发、发布失败、
   状态 CAS 失败释放 slot；`hv_restore` 用 longjmp 桩，成功转发路径可测。
5. `mmio_fwd.c`：探明 self；VM0 查 `HC_IO_REQ_PAGE(1)`、轮询 slot0；VM1 读
   `0x09010000` 期望 magic、写 `0xA5A5C3C3`；VM0 写 `COMPLETE` 后**循环重试**
   `HC_IO_REQ_DONE` 直到 `HC_OK`（有界），覆盖目标 CAS 前的 `HC_EBUSY` 瞬态；
   输出固定标记，`wait_ms` 自带；总等待小于 10 s harness 超时；`processed`/`value`
   用内联 acquire/release（`ldar`/`stlr` 或 `dmb ish` + 普通访问），不依赖 libcall；
   `svm_done` 用 0x0/0x100。
6. `make host-test` 预期失败（新状态/事件/hypercall 未实现），记录 RED 原文。
7. 提交：`[tests][test] mmio: cover forwarding wait and the io_req completion call`。

## 任务 2：实现（GREEN）

**状态机与调度**
- `hypervisor/include/vcpu_state.h`：`VCPU_BLOCKED_IO`（放在 `VCPU_BLOCKED` 之后）、
  `VCPU_EV_BLOCK_IO`、`VCPU_EV_WAKE_IO`；注释写清与 SUSPEND 唤醒的区别。
- `hypervisor/common/vm/vcpu_state.c`：两条新迁移（RUNNING→BLOCKED_IO、
  BLOCKED_IO→RUNNABLE）。
- `hypervisor/include/sched.h` + `common/sched/sched.c`：`sched_wake_io()`，只接受
  `BLOCKED_IO`，WAKE_IO + enqueue + kick；`sched_wake()` 仍只接受 `BLOCKED`。
- `hypervisor/arch/arm64/vmexit/vpsci.c`：`PSCI_AFFINITY_INFO` 把 `BLOCKED_IO` 计为 ON。

**等待上下文与回填钩子**
- `hypervisor/include/vm.h`：`struct vcpu` 增加
  `struct { bool active; bool is_write; u8 rt; } io_wait;`；声明
  `void vcpu_arch_io_complete(struct vcpu *v, u64 value);`。
- `hypervisor/arch/arm64/guest/vm.c`：实现钩子：active 时按 `is_write` 决定是否写
  `regs.x[rt]`（rt=31 跳过），`regs.elr_el2 += 4`，清 active。
- `hypervisor/arch/x86/stub/hooks.c`：空实现。

**MMIO 转发**
- `hypervisor/include/mmio.h` + `common/io/mmio.c`：新增
  `bool mmio_bus_has(u64 addr)`（只查 region，不调 handler）。
- `hypervisor/arch/arm64/vmexit/data_abort.h` + `data_abort_mmio.c`：
  `mmio_handle_data_abort(struct vcpu *v, struct arch_regs *regs, const struct abort_snapshot *fault)`
  ——显式传 vCPU，host 测试可构造独立对象，不在裸 `arch_regs` 上容器转换；
  `vmexit.c` 调用点传 `current_vcpu(), regs, fault`。
- `data_abort_mmio.c`（ISV=1 路径）：
  - dispatch 前判断 `!mmio_bus_has(info.ipa)`；
  - 仅当 `!vm_is_service(v->owner)`、`io_req_page_get(v->owner->id) != NULL`、
    `io_req_publish(page, v->vcpu_idx, &req, 0) != NULL` 时转发；
  - 填 `v->io_wait`；`vcpu_state_step(BLOCK_IO)` 成功后置 `io_wait.active`，
    失败则清 active、释放 slot 并 fail-closed；
  - `vcpu_arch_put(v); hv_restore();`（put 式保存，noreturn）；
  - ISV=0/pair 保持原 fail-closed。

**Hypercall**
- `hypervisor/include/hypercall.h`：`HC_IO_REQ_DONE HC_ID(HC_MOD_IO, 1)`。
- `hypervisor/common/hypercall/hypercall.c`：`HC_VERSION_MINOR` 3 → 4；
  `hc_io_req_done(caller, a1, a2, ret)`：
  - a1 宽度/`vm_by_id`/非自身/页存在 → 非法 `HC_ENODEV`；a2 `>= VCPUS_PER_VM`
    → `HC_EINVAL`；
  - 目标 vCPU 必须 `BLOCKED_IO` 且 `io_wait.active`；slot 必须 `COMPLETE`；
  - `vcpu_arch_io_complete(v, io_req_value(slot))`；`io_req_release(slot)`；
    `sched_wake_io(v)`；返回 `HC_OK`；
  - 非 COMPLETE/非等待态 `HC_EBUSY`（发布先于 BLOCK_IO CAS，Service VM 需有界重试）；
  - 表项 `HC_ROLE_SERVICE`，id 升序。

**测试桩**
- `tests/host/hypercall_test.c`、`tests/host/pause_confirmation_test.c`：定义
  `void vcpu_arch_io_complete(struct vcpu *v, u64 value)` 桩（记录调用）；
  hypercall_test 另定义 `sched_wake_io` 桩（不链接 sched.c）。

**验证**
- `make host-test` 全 PASS（新用例）。
- `make test` 全 `ALL PASS`（新增 mmio_fwd；hcall 0.4；比当前多 1 组）。
- `make test-linux` `Linux XVM PASS`。
- `check-arch-boundary` PASS；x86 stub 通过。
- 提交：`[kernel][feat] mmio: forward unhandled accesses through io_req`。

## 任务 3：独立验证

- 派测试专家 subagent 在待验 commit 上独立跑 host-test、make test、make test-linux、
  boundary；核对 mmio_fwd 的读/写两方向、阻塞不占 pCPU、VM0 完成计数、hcall 0.4；
  构造假阳性分析（本地设备路径不能误转发、Service VM 自身 fault 不能转发）。
- 关卡②：架构师 review；不通过修复后复验（2-strike）。

## 任务 4：文档与收尾

- `docs/reports/2026-11-28-hv023b-mmio-forward.md`：commit、门禁原文、独立复核、
  已知缺口、下一步（HSM-007/DM-010）。
- `docs/devlog/2026-11-28-hv023b-mmio-forward.md`：转发协议、等待/唤醒、hypercall 用法、
  SVM 扮演 Service VM 的证据。
- 提交：`[docs][docs] hv023b: design, plan, report and devlog`。
- 合入：`git rebase dev` → `git merge --ff-only` 到 `dev`，删除分支。
- Linear：H-149 评论证据；转发+等待落地后若仍缺 ISV=0/pair、超时、DM 接入，保持
  In Progress 或按实现范围关闭，写明剩余项。

## 完成判据

- `make host-test`、`make test`、`make test-linux` 全绿；
- dual SVM `mmio_fwd` 读/写两方向正向 + Service VM 完成路径；
- 独立测试专家复核通过；
- spec/plan/report/devlog 齐全，Linear 已同步。
