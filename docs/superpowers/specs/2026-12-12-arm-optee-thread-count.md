# ARM OP-TEE 中介层：转发 GET_THREAD_COUNT 并截断

> 2026-12-12。**来源**：路线图 HV-010/ARM-b（Jira HV-34）“OP-TEE 中介层”，进度记在 epic HV-3。
> **风险**：R3（中介层决定哪些 guest 的 smc 能到 EL3）。
> **时间盒**：半天。**状态**：已实现；关卡② PASS with nits（已修）。

## 背景与决定

Linux 的 optee 驱动在 probe 时发 `GET_THREAD_COUNT`（`0xB200000F`），用它初始化调用队列（`optee_cq_init`）。
中介层原来拒绝这个调用。xtest2 的旧日志里，两个 VM 各有一行 `[hv] optee: VMn call 0xb200000f refused`。
[xtest 演练报告](../reports/2026-12-09-arm-optee-xtest-rehearsal.md) 当时判断"无影响，保持拒绝"。

这个判断漏了一点。线程数为 0 时，`optee_cq_incr_sys_thread_count` 直接返回 false，所以
`tee_client_system_session` 返回 -EINVAL。SCMI-over-OP-TEE 这类内核客户端因此拿不到 system session，只打一行
"Could not switch to system session, do best effort"：Linux 不再给它预留线程，它只能和普通调用一起，靠 ETHREAD_LIMIT
重试去抢中介层每个 VM 的 2 个调用槽（`OPTEE_CALLS`）。

决定（2026-12-12）：转发这个调用，参数寄存器清零，把 OP-TEE 回的线程数截断到 `OPTEE_CALLS`，推翻 12-09 的"保持拒绝"。
截断的原因：VM 拿到的线程数应该是它在中介层真能同时发出的调用数，所以不能超过 `OPTEE_CALLS`。超过的话，Linux 的预留算错，
多出来的调用照样被 ETHREAD_LIMIT 挡回去。

与 Xen 的差异：Xen 不给 guest 转发这个调用，只在 probe 时自己查一次，用来定 `max_optee_threads`。这里转发并截断，
因为 Linux 拿到大于 1 的线程数才能开 system session。

## 设计

`optee_mediate` 的 switch 加一个 case：
- 用 `forward(x, vm_id, fwd, false)` 转发，x1–x7 清零；
- 返回 OK 且 x1 大于 `OPTEE_CALLS` 时，x1 改成 `OPTEE_CALLS`；
- 返回失败时原样透传。

设计模式：沿用白名单 switch 里"转发后再过滤答复"的写法（同 `EXCHANGE_CAPABILITIES`），不加新结构。

## 验证

- host（`optee_med_test`）：
  - 转发时参数寄存器为 0、Client ID 正确；
  - 线程数 0xA1、3 截断成 2，2、1、0 原样；失败答复原样；
  - 白名单穷举计数从 10 改为 11，点名拒绝表去掉 0xB200000F。
  - 变异：不截断、失败也截断、仍拒绝、x1 透传、阈值差一、截断值差一，全部失败。`>=` 代替 `>` 是等价变异。
- SVM `tee` 用例：GET_THREAD_COUNT 返回 NOT_SUPPORTED（普通 QEMU，没有 Trusted OS），或返回 OK 且线程数在 1..2。
  forbid 列表加了 `0xb200000f refused`。
- OP-TEE（QEMU secure=on，D 上 `optee-check.sh`）：
  - `tee` 用例通过；
  - xtest2 在 2-guest 固件下，两个 Linux VM 都没有 `0xb200000f refused`，xtest 结果和基线 138/138 一致。
  - 这里的 OP-TEE 是 `CFG_NUM_THREADS=2`，正好等于 `OPTEE_CALLS`，所以在 OP-TEE 环境里只能看到转发，看不到截断。截断由 host 测试覆盖。

## 不做

- 不在 VM 之间分配线程：虚拟化构建的 OP-TEE 每个 guest 分区各有 `CFG_NUM_THREADS` 个线程，VM 之间不争用。
  截断只是让 Linux 的计数对齐中介层每个 VM 的 `OPTEE_CALLS` 个槽。
- 不实现异步通知（`GET_ASYNC_NOTIF_VALUE`），它仍被拒绝。
