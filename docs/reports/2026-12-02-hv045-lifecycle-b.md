# HV-045/通用 片 B：运行期生命周期 hypercall 与 lifeline —— 切片报告

> 日期：2026-12-02。Linear [H-227](https://linear.app/jamestam/issue/H-227)（父票 HV-045 / H-208，批次 HV-Dynamic-VM）。
> 决定见 [ADR-0037 片 B 修订](../adr/0037-vm-lifecycle-state-machine.md)，设计见 [spec](../superpowers/specs/2026-12-02-hv045-lifecycle-b-design.md)，
> 原理见 [devlog](../devlog/2026-12-02-hv045-lifecycle-b.md)。片 A 见 [片 A 报告](2026-12-02-hv045-lifecycle-a.md)。

## 交付

| commit | 内容 |
|---|---|
| `b9e97eb` | host：`vm_lifecycle`、`hypercall`、`sched`、`pause_confirmation` 的生命周期与“确认前保存”用例；SVM 用例 `lifecycle`（双 VM 与共享核两种 profile，进 `make test`）；两个 SVM 用例的在线数加掩码、版本期望 1.2 |
| `95980d8` | 四个 hypercall 与查询字新位（ABI 1.2）、`sched_vm_start`、lifeline（`vm_lifeline_post`、PSCI 关机 / 重启发布）、复位丢弃待处理 MMIO、`HC_IO_REQ_DONE` 进生命周期锁、暂停确认前保存驻留 vCPU、create 失败统一为 ENOMEM |

## 验证

- RED（测试提交，旧实现）：host 测试编译失败（`vm_lifeline_post`、`VM_LC_ENOMEM`、`lifeline` 字段等不存在）；
  “确认前保存”的断言在旧调度器上失败（`put_target == 1`）。
- 变体检查：去掉 RUNNABLE / BLOCKED_IO 的确认前保存，两个新用例失败；去掉排除时的保存或 `prev = NULL`，原有用例失败。
- QEMU `test-qemu-lifecycle`：独立运行双 VM 5/5、共享核 3/3。
- GREEN（`95980d8`，`build/test-*` 清空后从零构建）：`make host-test` 通过（`vm_lifecycle` 348、`hypercall` 223、`scheduler` 83、`pause_confirmation` 386 条断言）；`make test` 32 项 ALL PASS（新增 `test-qemu-lifecycle` 与 `-xvm2`；arch 边界通过；pause-fault 的“service reported quiescence FAIL”是预期的受控红）；`make test-linux` ×3 全 PASS（DM-007 hvc0 回显 tx 12 rx 12、XL-017 窗口行不变）；`make test-x86-stub` 通过。

## 关卡②（`REVIEW.md`，R3：调度器保存时机、PSCI、ABI、并发）

结论 changes requested（2 major + 4 minor），全部处理：

1. **major M1** 静默不等于“都已保存”：暂停的踢核先被当成抢占，驻留 vCPU 已是 RUNNABLE，安全点两个分支都不命中，
   不保存就确认（审查者在 host 测试里证明）。**已修**：RUNNABLE 也在确认前保存；补“踢核 → 抢占”与 BLOCKED_IO 两个用例。
   BLOCKED 不保存（物理定时器是它的唤醒源），复位的安全性写进 ADR：vCPU 全 OFF 且未运行过，`vcpu_arch_load` 全部重新初始化。
2. **major M2** 复位与 `HC_IO_REQ_DONE` 竞争：检查通过后、写寄存器前被复位，重启的 vCPU 从入口 +4 开始；DM 复位后
   才写 COMPLETE 会让槽位停在 COMPLETE。**已修**：`HC_IO_REQ_DONE` 在生命周期锁内；“复位前排空 io 请求”写成 DM 义务。
3. minor：测试覆盖不足（BLOCKED_IO 保存无人覆盖；SVM 用例没走真实的 lifeline → 暂停 / 复位 / 启动）。**已补**：两个 host
   用例；SVM 用例按 DM 的方式处理 lifeline 事件，guest 第三次启动，第二个事件序号为 2。
4. minor：电平线与直通在复位后残留。**记为 DM 义务**（复位前拉低电平线、`PTDEV_RELEASE`），ADR 片 B 修订 7。
5. minor：`EPERM` 的注释描述不可达。**已改**。
6. minor：hypercall 层自己入队 / 踢核，绕开调度器包装。**已改**为 `sched_vm_start`，与 pause / resume 并列。

审查确认无问题：三处排除后 `prev = NULL`（不重复保存，重新进入走 resume，H-179 无影响）、并发扫成 OFF 时不保存、
resume 的入队与踢核交错、复位后的自重选 / launched 分叉、`cur_vcpu` 仍指向已保存 vCPU 时的注入路径、锁外入队对
暂停 / 复位 / 恢复、lifeline 的 CAS 与回绕、upcall 的上下文、`lc_to_hc`、仓内查询字读者、HSM 报告 1.1 不受影响。

## 门禁里出现过的一次失败

第一次全量 `make test` 中 `test-qemu-lifecycle` 失败：VM1 第三次启动的打印插进了 VM0 “lifeline start rc=0” 那一行
（控制台按字节共享）。行为本身正确，是用例时序：重启的 guest 先等 300 ms 再打印。修正后独立运行双 VM 5/5、
共享核 3/3，再从零跑全量门禁。

## 已知缺口

- HSM ioctl（HSM-002 / H-110）；DM 消费 lifeline（DM-003）；arm64 销毁与 VMID 回收（HV-045/ARM）；内存清零（HV-035）。
- 复位保留 virq 认领 / 电平与 ptdev 绑定（DM 义务）；MEM_REGION 不设上限（ADR 片 B 修订 9 的触发条件）。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（2 major + 4 minor 全部处理）；gate 修复 1 次（用例时序）；Linux gate 3/3。
