# HV-023b MMIO 未命中转发与 IO 等待/唤醒：切片报告

> 日期：2026-11-28。分支 `feature/hv023b-mmio-forward`，合入 `dev`。
> Linear [H-149](https://linear.app/jamestam/issue/H-149/hv-023-mmio-trap-框架)。
> 设计：[spec](../superpowers/specs/2026-11-28-hv023b-mmio-forward-design.md)；
> 计划：[plan](../superpowers/plans/2026-11-28-hv023b-mmio-forward.md)。

## 交付

- **提交**
  - `4739e3f`（唯一 test）：`BLOCKED_IO`/`WAKE_IO` 状态期望、`sched_wake_io` 用例、
    `HC_IO_REQ_DONE` host 覆盖、dual SVM `mmio_fwd`、`HC_VERSION` 0.4 期望；RED。
  - `7118c90`（GREEN）：生产实现。
  - 本 doc 提交：spec/plan/report/devlog。
- **状态机**：`VCPU_BLOCKED_IO` + `VCPU_EV_BLOCK_IO`/`VCPU_EV_WAKE_IO`；`sched_wake`
  只唤醒 SUSPEND 的 `BLOCKED`，`sched_wake_io` 只唤醒 IO 等待；`sched_vm_resume`
  跳过等待态；`PSCI_AFFINITY_INFO` 计为 ON。
- **转发**：用户 VM 的 ISV=1、无注册 region 的访问 → `io_req_publish` → 填 `io_wait`
  → `BLOCK_IO` CAS → put 式保存 → `hv_restore`。Service VM 自身、已注册 handler 失败、
  发布/CAS 失败仍 fail-closed（park）。
- **完成**：`HC_IO_REQ_DONE`（`0x87000201`，Service-only）校验 COMPLETE + `BLOCKED_IO`
  + active，调用 arch 钩子回填 GPR/ELR、释放 slot、`sched_wake_io`。`HC_VERSION` 0.4。

```mermaid
sequenceDiagram
    participant G1 as VM1 vCPU0
    participant E as EL2
    participant P as VM1 io_req page
    participant S as VM0
    G1->>E: load 0x09010000 (no region)
    E->>P: publish READ
    E->>E: BLOCK_IO + put-save + hv_restore
    S->>P: PENDING, value=magic, COMPLETE
    S->>E: HC_IO_REQ_DONE(1,0)
    E->>G1: x[rt]=magic, ELR+=4
    E->>P: release FREE
    E->>E: sched_wake_io
    G1->>G1: 继续执行
```

## 关卡①（架构师）

结论 **APPROVE_WITH_CHANGES**。两个阻塞项已修：

1. `data_abort_test` 会被转发路径破坏：`mmio_handle_data_abort` 改为显式接收
   `struct vcpu *`；host 测试包 `struct vcpu`、补链接与 `vcpu_arch_put`/`hv_restore`
   桩、`tests/host/arch/percpu.h` 主机垫片；新增转发成功/Service VM/槽忙/CAS 失败用例。
2. `HC_IO_REQ_DONE` 必须允许 Service VM 在目标 `BLOCK_IO` CAS 前重试 `HC_EBUSY`；
   SVM 用例有界重试，spec 记录瞬态。

非阻塞项也已落：`io_wait.active` 在 CAS 失败时清除；改用 put 式保存（vtimer 影子
IMASK，resume 重新拉起）；pause 测试循环扩到 `BLOCKED_IO`；错误码统一（a1 →
`HC_ENODEV`，a2 → `HC_EINVAL`）；版本 0.4 与 mmio_fwd CFLAGS/-mgeneral-regs-only 同步。

## 门禁（待验 commit 7118c90）

- `make host-test` exit 0：`hypercall PASS (85 assertions)`、`io_req PASS (158)`、
  `data_abort`/`sched`/`vcpu_state`/`vcpu_state_race` 全 PASS。
- `make test` exit 0：**27 组 ALL PASS**；新增 `FWD: vm0 handler start` / `read req` /
  `write req` / `handled 2`、`FWD: vm1 read ok` / `write done` 与两条
  `SVM HVC: done`；`HCALL: vm0/vm1 version 0.4`。唯一 FAIL 是既有的
  `pause_fault` 预期受控红（ADR-0009）。
- `make test-linux` exit 0：`Linux XVM PASS`。
- `check-arch-boundary` PASS；x86 stub、check-offsets 随 `make test` 通过。

## 关卡②（独立测试专家）

在待验 commit `7118c90` 上独立复跑，结论 **APPROVE_WITH_FINDINGS**（无阻塞）：

- `make host-test` exit 0：`data_abort_test: 874 assertions, 0 failures`、
  `hypercall PASS (85)`、`scheduler PASS (68)`、`state race PASS (500000 rounds)`、
  `pause_confirmation PASS (359)`、`host_test PASS (239)`。
- `make test` exit 0：27 组 ALL PASS；唯一 FAIL 是 `pause_fault` 预期受控红。
- `make test-linux` exit 0：`Linux XVM PASS`；`check-arch-boundary` PASS。
- `make test-qemu-mmio-fwd` 独立 exit 0：9 条 PASS，含两条 done。
- 假阳性分析：`0x09010000` 不在任何已注册 region；两个 magic 只由 Service VM 的
  共享页写入；`HC_IO_REQ_DONE` 要求 `BLOCKED_IO + io_wait.active`，所以 EL2 自旋的
  vCPU 只会得到 `HC_EBUSY`。QEMU 证明往返与状态守卫，不证明 pCPU 真的切换——后者
  由 host `sched_test` 与状态机证明。

非阻塞发现（记录为缺口）：

1. 两个 Service vCPU 并发对同一目标调 `DONE` 时是 check-then-act（state/active/slot
   无 claim/CAS），可能重复执行 `vcpu_arch_io_complete`（重复 `ELR += 4`）。当前单
   Service vCPU 场景不触发；HSM/DM 接入时应按目标串行化或加 CAS。
2. host `data_abort_test` 只覆盖转发的 READ；WRITE 的方向/值仅由 QEMU 覆盖。
3. arch 回填钩子不在任何 host binary；GPR/ELR 行为由 QEMU 续跑验证。
4. `PSCI_AFFINITY_INFO` 对 `BLOCKED_IO` 的 ON 判定只有代码覆盖，无该状态的查询用例。
5. ISV=1 写回带（base register writeback）转发未覆盖；与既有本地 ISV=1 路径相同，
   ISS 不可见，Linux `readl/writel` 形态不受影响。
6. 已知缺口：无超时/cancel（stranded `BLOCKED_IO`）、SYSTEM_OFF 不清 PENDING slot、
   定时器投递延到 resume（真机未验）、1000 次 DONE 重试是启发式。

## 已知缺口 / 风险

- 只转发 ISV=1 单寄存器；ISV=0 / LDP/STP / writeback 仍 park。
- 没有超时：Service VM 不完成时目标 vCPU 永远 `BLOCKED_IO`（Service VM 是受信组件）。
- SYSTEM_OFF 不清理 PENDING slot；目标被 stop 后 DONE 返回 `HC_EBUSY`。
- QEMU 只证明往返与唤醒正确；“是否真的让出 pCPU”由 host `sched_test` 的离队断言
  与状态机代码证明，不是 QEMU 观察。
- 测试用 SVM 扮演 Service VM，不是真实 DM；Linux DM 接入后需复验 Normal 映射与通知。
- 并发 `DONE` 无 claim/CAS（见关卡②发现 1）；单 Service vCPU 下不触发，HSM/DM 接入时
  按目标串行化或补 CAS。
- host 的转发用例只覆盖 READ；WRITE 与 arch 回填只有 QEMU 证据。

## 下一步

HSM-007（io_req 轮询与分发）与 DM-010（MMIO 设备注册表）接真实消费者；HSM/DM 落地后
补超时、多 vCPU 与 ISV=0 形态。
