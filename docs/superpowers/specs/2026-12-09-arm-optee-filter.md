# ARM OP-TEE 中介层 · 第 1 片：调用过滤

> 2026-12-09。**来源**：路线图 HV-010/ARM-b（Jira HV-34，原 Linear H-283）“OP-TEE 中介层”。
> **风险**：R3（决定哪些 guest 的 smc 能到 EL3；放错一个就让 Service VM 能让 OP-TEE 读写任意非安全物理内存）。
> **时间盒**：本片 1 个工作日。**状态**：已实现；关卡② approve（4 条 minor 已修）。

## 选题与切分（架构师裁定）

HV-34 原判“验收在 RK3588 + TF-A + OP-TEE 上”。复核：QEMU `virt,secure=on` 加 TF-A 与打开虚拟化的 OP-TEE 可以在本机搭出验收环境；
源码已取到 `hv-artifacts/optee/`，但编译下载来的第三方代码被本机权限设置拦下，需要用户许可（已在报告中提出，未绕过）。
因此按“先把危险堵住，再做功能”切成三片：

1. **本片：调用过滤**。今天 `SMC_FORWARD` 把 Service VM 的任何 Trusted App / Trusted OS 调用原样转给 EL3，包括带物理地址的
   `CALL_WITH_ARG`。改为照 Xen 的白名单逐个函数号放行：只转发不带内存的调用并清空参数寄存器，其余在 EL2 拒绝。
   做完后“带内存的调用到不了 EL3”成立，RK3588 板级打开 `BOARD_SMC_FIRMWARE` 不再把 Service VM 放进 TCB。
2. 下一片：`CALL_WITH_ARG` 与 RPC 的参数翻译（guest IPA → PA、按页校验属于调用方、影子参数页、RPC 共享内存登记），
   `VM_CREATED` / `VM_DESTROYED`。纯逻辑部分 host 测试；正向验收需要真实 OP-TEE。
3. 验收环境：QEMU `secure=on` + TF-A + OP-TEE（`CFG_NS_VIRTUALIZATION=y`），本 hypervisor 作为 BL33，Service VM 跑 `xtest`。等用户许可。

## 现状（读代码核实）

- `smc_route.c`：OEN 48–63（Trusted App / Trusted OS）在“Service VM 且板级有 smc 固件”时 FORWARD，其余 DENY。
- `vmexit.c` 的 `smc_forward`：x0–x7 原样带到 EL3，只把 w7[15:0] 改成 `vm id + 1`（Client ID）。
- qemu_virt 的 `BOARD_SMC_FIRMWARE` 为 1：QEMU 的 PSCI 模型对 TEE 号一律回答 NOT_SUPPORTED。

## 决定

### D1 新模块 `vmexit/optee_med.c`，挂在 FORWARD 之后

`smc_route()` 不变（它只按 OEN 分类）；FORWARD 分支改调 `optee_mediate(x, vm_id, smc_forward)`：返回 true 时 x0–x3 是给 guest 的回答
（转发得来或本地给出），false 时拒绝，`handle_smc` 打一行 `[hv] optee: VM<n> call 0x... refused` 并回 NOT_SUPPORTED。
转发动作作为回调传入（`smc_forward` 改为接收寄存器数组），模块不含汇编，可 host 测试。

### D2 白名单（与 Xen `optee_handle_call` 对齐）

| 函数号 | 处理 |
|---|---|
| `CALLS_UID` `0xBF00FF01`、`CALLS_REVISION` `0xBF00FF03`、`GET_OS_UUID` `0xB2000000`、`GET_OS_REVISION` `0xB2000001`、`DISABLE_SHM_CACHE` `0xB200000A`、`ENABLE_SHM_CACHE` `0xB200000B` | 转发，x1–x7 清零（w7 的 Client ID 由 `smc_forward` 写） |
| `GET_SHM_CONFIG` `0xB2000007` | 本地回 `ENOTAVAIL`：保留共享内存是物理区间，没有 VM 映射它 |
| `EXCHANGE_CAPABILITIES` `0xB2000009` | 转发前 guest 能力只留 UNIPROCESSOR；回来后只留 UNREGISTERED / DYNAMIC_SHM / MEMREF_NULL，去掉 RESERVED_SHM；没有 DYNAMIC_SHM 时回 `ENOTAVAIL` |
| 其余（`CALL_WITH_ARG`、`RETURN_FROM_RPC`、`CALL_WITH_RPC_ARG`、`CALL_WITH_REGD_ARG`、`VM_CREATED`/`VM_DESTROYED`、`BOOT_SECONDARY`、`L2CC_MUTEX`、`CALLS_COUNT`、线程数与异步通知、其他 Trusted OS 与 Trusted App、SMC64 形式） | 拒绝，不到 EL3 |

与 Xen 的差异：`CALLS_COUNT` Xen 本地回答，这里拒绝（Linux 驱动不用）；带内存的调用 Xen 已支持，这里留到下一片。

> 线程数（`GET_THREAD_COUNT` `0xB200000F`）后来改为转发并截断，已由 [GET_THREAD_COUNT 转发](2026-12-12-arm-optee-thread-count.md) 补上。

### 设计模式对照

保护代理（GoF Proxy 的 protection proxy）：中介层与 TEE 同接口，只放行允许的调用；转发动作用回调注入（Strategy 的最小形态），
与 `smc_route` 的“纯函数 + host 测试”同一做法。没有引入 Xen 的 `tee_mediator_ops` 函数表：只有 OP-TEE 一种 TEE，表只会有一个实现。

## 验收

- host：`optee_med_test`——每个放行号转发且 x1–x6 清零、x7 不动；`GET_SHM_CONFIG` 不转发；能力双向过滤与失败透传；
  点名的拒绝号不转发、寄存器不被改；OEN 48–63 × fast/yielding × SMC32/64 × 全部 65536 个功能号穷举，只有白名单的 8 个通过。
- QEMU：`make test-qemu-tee`（进 `make test`，第 45 个场景）——Service VM 发出放行、本地回答、拒绝三类调用；放行的号没有拒绝行
  （forbid 文件），拒绝的号各有一行。`test-qemu-psci` 与 `test-qemu-dual` 的原有 SMC 断言保持。
- 门禁：`make host-test`、`make test`、`make test-linux`、x86 SVM / VMX。

## 与开虚拟化的 OP-TEE

`CFG_NS_VIRTUALIZATION=y` 的 OP-TEE 只接受已由 hypervisor 用 `VM_CREATED` 登记过的客户端，否则对每个调用都回 `ENOTAVAIL`
（OP-TEE `thread_optee_smc.c`）。本片不发 `VM_CREATED`，所以对这种 OP-TEE，Service VM 的 Linux 驱动在 “api uid mismatch” 处停下——
安全，但不可用；对不开虚拟化的 OP-TEE，驱动能探测成功，之后带内存的调用被拒。登记客户端属于下一片。

## 关卡②

独立评审（只读 subagent，REVIEW.md，R3）：逐个核对 OP-TEE 4.4.0 `entry_fast.c`，放行的调用都不从 a1–a6 读地址、不回物理地址；
`DISABLE_SHM_CACHE` 回的 cookie 来自 RPC 分配，本片没有带内存的调用，缓存为空，且 Linux 驱动需要它返回 OK / ENOTAVAIL 才不死等；
能力过滤与 Xen 一致；拒绝回全 1，在 Linux 的 SMC32 比较里等于 `UNKNOWN_FUNCTION`，不会被当成 RPC。**approve**，4 条 minor：
1. 放行调用的 x7[63:16]（SMCCC 的 Secure OS ID 等）仍是 guest 的 → 清零范围扩到 x7，`smc_forward` 只写 Client ID。
2. 拒绝日志没有上限，Service VM 用户态（任何 TEE 客户端）可以刷 → 与 set/way 日志一样封顶 64 行。
3. 4 个变异没被抓到（失败时也过滤能力、只清 x2、忽略 ID 的 23:16 位、去掉 `(u32)`）→ 补断言，前三个复跑确认被抓；第四个是失败封闭。
4. 过时描述：`psci.c` 注释、`smc_forward` 注释、架构文档的原样转发描述、本节的 `CFG_NS_VIRTUALIZATION` 说明 → 均已改。

## 不做

带内存调用的翻译与 RPC（下一片）；`VM_CREATED`/`VM_DESTROYED` 通知；真实 OP-TEE 上的正向验收（需要用户许可编译 TF-A / OP-TEE，
或在 RK3588 上）；非 OP-TEE 的 Trusted OS（白名单以外全部拒绝，换 TEE 时另写）。
