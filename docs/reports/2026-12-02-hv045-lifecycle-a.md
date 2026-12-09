# HV-045/通用 片 A：VM 生命周期状态机与生命周期锁 —— 切片报告

> 日期：2026-12-02。Linear [H-227](https://linear.app/jamestam/issue/H-227)（父票 HV-045 / H-208，批次 HV-Dynamic-VM）。
> 决定见 [ADR-0037](../adr/0037-vm-lifecycle-state-machine.md)，设计见 [spec](../superpowers/specs/2026-12-02-hv045-lifecycle-a-design.md)，
> 原理见 [devlog](../devlog/2026-12-02-hv045-lifecycle-a.md)。本票分两片，本文是片 A。

## 交付

| commit | 内容 |
|---|---|
| `693454b` | host `vm_lifecycle_test`（假钩子取真页与真标识：每个合法 / 非法迁移、arch 失败、Service VM 保护、暂停 / 静默前置、复位后 vCPU 未运行、100 次循环不泄漏）；`hypercall_test` 加“非 STARTED 的 VM 不能暂停 / 恢复 / 改表”；暂停测试的 VM 以 STARTED 起步、CAS 竞争改走调度器 |
| `1800875` | `vm.h` 的 `lc` / `lc_lock` 与 `VM_LC_*` 接口；`common/vm/vm_lifecycle.c`；钩子改名与新增（arm64、x86 桩）；`vm_init` 走 create + start；PAUSE / RESUME / MEM_REGION 在锁内；`spinlock.h` 写明例外 |

## 验证

- RED（测试提交，旧实现）：`vm_lifecycle_test` 无法构建（`vm_lifecycle.c` 不存在）。
- 实现过程中的两处：暂停测试的 CAS 竞争用例在锁下自死锁（竞争动作在测试点里再发 hypercall），改为直接调调度器——
  hypercall 层已不可能产生这种交错；假钩子的标识回收写错（释放最低位而不是自己的），修正后循环不泄漏。
- GREEN（`1800875`，`build/test-*` 清空后从零构建）：`make host-test` 通过（`vm_lifecycle` 342、`hypercall` 192、`pause_confirmation` 355 条断言）；`make test` 30 项 ALL PASS（4 静态 + QEMU 场景，arch 边界通过；pause-fault 的“service reported quiescence FAIL”是预期的受控红）；`make test-linux` ×3 全 PASS（DM-007 hvc0 回显 tx 12 rx 12、XL-017 窗口行不变）；`make test-x86-stub` 通过。

## 关卡②（`REVIEW.md`，R3：Stage-2 改表与 resume 的串行化）

结论 changes requested（1 major，潜在）：

1. **major M1** 复位不清 `launched`：复位后再启动，vCPU0 走 `vcpu_arch_resume`，带着复位前的 EL1 状态（MMU 开）跳到
   内核入口——与早先 Day-4 崩溃同类。片 B 之前没有运行期复位，所以是潜在的。**已修**：`vcpus_off` 清 `launched`，
   测试断言 create 与 reset 后都未运行；两处说“复位重写全部字段”的注释更正。
2. minor：新加的 `lc != STARTED` 检查没有测试。**已补**（暂停 / 恢复返回 EINVAL、改表返回 EBUSY 且不动暂停位）。
3. minor：`spinlock.h` 的“持锁不踢核、不打印”规则与 ADR 的“短时持有”不再准确。**已改**（例外写进规则；MAP 在锁内
   逐页、时长与长度成正比，交片 B 定上限）。
4. minor：复位时以普通写改 vCPU 状态，与唤醒路径的 CAS 构成 C11 数据竞争。**已改为 release 存储。**
5. minor：create 的错误码可能与 `VM_LC_EINVAL` 同值。**已在代码与 spec 写明**，片 B 的 hypercall 统一答复。
6. minor：钩子契约表、x86 文档、ADR 图与措辞。**已改**。

审查确认：无死锁（`lc_lock` 只在 hypercall 与启动路径取，先于其他锁；持锁时踢的 pCPU 与 printk 都不需要它；全零
初始化即有效票锁）；迁移与 ADR 一致；暂停纪元单调，复位 / 销毁后旧确认槽不会被误认；启动路径与 STARTED VM 的
返回码不变；新的 EINVAL 只影响 create 失败的槽（以前可以“暂停”一个没有 Stage-2 的 VM，再对它改表）；测试的修改
仍钉住 CAS 保护。片 B 清单写进 spec（运行期 create 发布配置、复位不清 io_wait / io_req / virq、其它 hypercall 不查
`lc`、MEM_REGION 时长、不能对自己复位 / 销毁、arm64 销毁前清寄存器）。

## 已知缺口

- 片 B（hypercall、HSM、lifeline）；arm64 VM 销毁（HV-045/ARM）。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（1 major + 5 minor 全部处理）；gate 修复 0 次；Linux gate 3/3。
