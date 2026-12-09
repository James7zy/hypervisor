# 切片报告：OP-TEE 中介层第 2b 片（`CALL_WITH_ARG` 影子参数翻译）

> 2026-12-09。来源：路线图 HV-010/ARM-b（Jira HV-34）。设计见 [spec](../superpowers/specs/2026-12-09-arm-optee-call-with-arg.md)。

## 选题（架构师裁定）

2a 片之后 Service VM 是 OP-TEE 的合法客户端，但带内存的调用仍全部拒绝，打不开任何会话。本片照 Xen 做影子参数翻译，
让 Service VM 能对伪 TA / 内嵌 TA 开会话、调用、注册共享内存。RPC 共享内存（从 REE 文件系统加载 TA 所需）留给 2c。

## 提交

| commit | 内容 |
|---|---|
| `dea6fa8` | `[arch][feat] optee`：`s2_lookup_ram` / `stage2_ram_gpa2hpa`；中介层端口（转发、RAM 页 PA、页内拷贝）；2 个影子槽（本机 OP-TEE 2 个线程；镜像空间只够这么多）；参数与 NONCONTIG 页表翻译；RPC 循环与挂起 / 恢复 |
| `0c98a1e` | `[tests][test] optee`：host 假 guest RAM + 理解影子的假 OP-TEE；`s2_lookup_ram` 用例；`tee` guest 的拒绝用例与完整会话 |
| 文档提交 | spec、本报告、`current-architecture.md` |

## 验证

| 项 | 结果 |
|---|---|
| host | `optee_med_test` 271 条断言（槽数 2）；`s2_test` 53277 条 |
| 变异 | 20 个（页越界、参数上限、未知位、类型 4、原始 TMEM、NONCONTIG 在 VALUE 上、两张页表、页项非 RAM / 不对齐、空长度、恢复 `buf_ptr`、重钉 `num_params`、UNKNOWN 当 RPC、跨 VM 恢复、恢复带 a1、终态释放槽、ALLOC 回 PA 0 等）全部被抓 |
| 普通 QEMU（`make test-qemu-tee`） | 三类 `EBADADDR`、`ERESUME` 本地回答；合法参数被转发（回 NOT_SUPPORTED）；拒绝行不出现 |
| **真实 OP-TEE**（本机 QEMU `secure=on`，TF-A v2.12 + OP-TEE 4.4.0 开虚拟化） | 同一 guest：注册两页共享内存 → 向设备枚举 PTA 开会话 → 以 RMEM 调用 → 关会话 → 注销，全部成功，打印 `SVM: tee: OP-TEE session opened, invoked, closed`；日志留在 `hv-artifacts/optee/evidence-call-with-arg.log` |
| 门禁（head `0c98a1e`） | host-test、`make test`（52 组 ALL PASS）、`make test-linux`、x86 SVM、VMX、RK3588 构建全部 rc=0 |

该 guest 的 RAM 是 IPA = PA，真实 OP-TEE 一项看不出翻译；翻译与“PA 不回写”由 host 测试证明（假 RAM 的 PA ≠ IPA）。

## 架构师评审（关卡②，R3）

request changes（小），无 Major：对照 OP-TEE 4.4.0 未找到任何 guest 值不经翻译成为 OP-TEE PA 的路径。两条 Medium——`num_params`
重钉缺测试、“无内存”回 PA 0 在 DRAM 从 0 开始的板子上可能被映射——与 8 条 minor 全部处理，见 spec「关卡②」。

## 已知缺口

- RPC 共享内存（2c）：不能从 REE 文件系统加载 TA，Linux Service VM 上的 `xtest` 要等 2c。
- 挂起槽不随 VM 消失回收；注册的共享内存以 PA 留在 OP-TEE，依赖 Service VM 的 PA 集合静态不变。
- 真实 OP-TEE 只在本机环境；RK3588 原厂 OP-TEE 3.13 与真实 cache 未验证（等串口权限）。
