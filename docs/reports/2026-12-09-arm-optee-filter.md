# 切片报告：ARM OP-TEE 调用过滤（中介层第 1 片）

> 2026-12-09。来源：路线图 HV-010/ARM-b（Jira HV-34，原 Linear H-283）“OP-TEE 中介层”。
> 设计见 [spec](../superpowers/specs/2026-12-09-arm-optee-filter.md)，用法与排查见 [devlog](../devlog/2026-12-09-arm-optee-filter.md)。
> 上一片：[guest 的 FEAT_MOPS](2026-12-09-arm-hcrx-mops.md)。

## 选题（架构师裁定）

HV-34 原判“验收在 RK3588 + TF-A + OP-TEE 上”。复核后切成三片：本片先把危险堵住（带物理地址的 OP-TEE 调用不再原样到 EL3），
下一片做带内存调用的翻译与客户端登记，第三片在 QEMU `secure=on` + TF-A + OP-TEE 上做正向验收。第三片所需的 TF-A / OP-TEE 源码已取到
`hv-artifacts/optee/`，但编译下载的第三方代码被本机权限设置拦下，已向用户提出，未绕过。

## 提交

| commit | 内容 |
|---|---|
| `f2b185a` | `[arch_virt][feat] smc`：`vmexit/optee_med.c` 白名单，挂在 `SMC_FORWARD` 之后；`smc_forward` 改收寄存器数组；拒绝行封顶 64 行 |
| `9e1fa4e` | `[tests][test] smc`：`optee_med_test`（155 条断言，含全部 Trusted App / Trusted OS 功能号穷举）；SVM 场景 `tee` 与 `make test-qemu-tee`（`make test` 增至 45 个 QEMU 场景）；`psci.c` 注释 |
| 文档提交 | spec、本报告、devlog、`current-architecture.md`、`CLAUDE.md`（场景数） |

## 验证

全部在 head `9e1fa4ec` 上逐个串行运行（同一时刻只有一个 QEMU）：

| gate | 结果 |
|---|---|
| `make host-test` | rc=0（`optee mediator PASS (155 assertions)`） |
| `make test` | rc=0，52 组 `ALL PASS`（含 `test-qemu-tee`；`test-qemu-psci`、`test-qemu-dual` 的原有 SMC 断言不变） |
| `make test-linux` | rc=0，`Linux XVM PASS` |
| `make test-x86`（SVM） | rc=0，11 个场景 PASS |
| `make X86=vmx test-x86`（KVM） | rc=0，11 个场景 PASS |

`test-qemu-tee`：`GET_SHM_CONFIG` 回 `ENOTAVAIL`（本地）；`GET_OS_UUID`、`EXCHANGE_CAPABILITIES` 没有拒绝行（转发，QEMU 回
NOT_SUPPORTED）；`CALL_WITH_ARG`、`VM_CREATED`、Trusted App 各有一行 `[hv] optee: VM0 call 0x... refused`。QEMU 分不出“转发后回
NOT_SUPPORTED”与“本地静默回 NOT_SUPPORTED”，这一点由 host 测试的假固件覆盖。变异（评审与作者在副本里跑）：去掉清零、把
`CALL_WITH_ARG` / `CALLS_COUNT` 加进白名单、去掉能力掩码、保留 RESERVED_SHM、去掉 `ENOTAVAIL` 规则、失败时也过滤能力、只清 x2、
忽略 ID 的 23:16 位、不清 x7——都被 host 测试抓到。

时间盒：本片 1 个工作日，当天完成，未超。度量：关卡② 一轮 approve（4 条 minor，修复 squash 进对应提交后门禁首次即通过）。

## 架构师评审（关卡②）

独立评审（只读 subagent，REVIEW.md，R3）对照 OP-TEE 4.4.0 源码、Xen `optee.c` 与 Linux `smc_abi.c`：放行的调用都不读地址、不回物理地址；
`DISABLE_SHM_CACHE` 必须放行（Linux 驱动只在 OK / ENOTAVAIL 时退出循环），本片下缓存为空；能力过滤与 Xen 一致；拒绝回全 1 在 SMC32 比较里
等于 `UNKNOWN_FUNCTION`，不会触发 RPC 循环；非 Service VM 仍在 `smc_route` 被拒。**approve**，4 条 minor 全部修复：
1. 放行调用的 x7[63:16] 仍是 guest 的 → 清零扩到 x7。
2. 拒绝日志无上限，Service VM 用户态可刷 → 封顶 64 行。
3. 4 个变异存活 → 补断言，复跑确认被抓（第四个“去掉 `(u32)`”失败封闭，不补）。
4. 过时描述（`psci.c`、`smc_forward` 注释、架构文档、开虚拟化的 OP-TEE 的行为）→ 均已改。

## 已知缺口

- **不能开 TEE 会话**：`CALL_WITH_ARG` 与 RPC 被拒；开虚拟化的 OP-TEE 因没有 `VM_CREATED` 对所有调用回 `ENOTAVAIL`。下一片。
- **没在真实 OP-TEE 上跑过**：需要用户许可编译 TF-A / OP-TEE，或等 RK3588。
- `CALLS_COUNT` 被拒（Xen 本地回答）；Linux 驱动不用。

## Jira 同步

合入 develop 后在 HV-34 评论提交、门禁结果与报告路径；票保持 In Progress（还有第 2、3 片）。
