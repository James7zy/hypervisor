# 切片报告：OP-TEE 中介层第 2c 片（RPC 共享内存）

> 2026-12-09。来源：路线图 HV-010/ARM-b（Jira HV-34）。设计见 [spec](../superpowers/specs/2026-12-09-arm-optee-rpc-shm.md)。

## 选题（架构师裁定）

2b 片之后只有伪 TA / 内嵌 TA 可用：OP-TEE 向正常世界要的 RPC 内存被本地回“无内存”。本片照 Xen 把 `RPC_ALLOC` /
`RPC_FREE` / `RPC_CMD` 交给 Service VM（它扮演 tee-supplicant），从而能从 REE 文件系统加载 TA。

## 提交

| commit | 内容 |
|---|---|
| `cfa1927` | `[arch][feat] optee`：RPC 参数影子池（按 VM + cookie）；`RPC_CMD` 出向原样拷贝、带 PA 的 TMEM 不交出；回程只取结果字段；`SHM_ALLOC` 缓冲区翻译；`RPC_FREE` / `DISABLE_SHM_CACHE` 释放；影子页改从 Stage-2 页池取（`stage2_page_take`，端口第四个操作） |
| `353a151` | `[tests][test] optee`：host 按计划走的假 OP-TEE（ALLOC → LOAD_TA → SHM_ALLOC → FREE 等）；`tee` guest 成为最小 supplicant |
| 文档提交 | spec、本报告、`current-architecture.md` |

## 设计中途的两个决定

- **影子页出镜像**：RPC 参数页加 8 KB 后 `linux_smmu` 镜像再次越过 `0x40200000`。改为在第一次 std 调用时从 Stage-2 表页池取
  全部 6 页（含 2b 的 4 页）。没有 OP-TEE 客户端时一页不占；镜像比 develop 小 16 KB（`linux_smmu` 余量 14 KB → 26 KB）。
  不在 `VM_CREATED` 成功时取，是因为普通 QEMU 上注册必然失败，`make test` 的拒绝用例会跑不到。
- **不做 PA → IPA 反译**：读 OP-TEE 4.4.0 的 `get_rpc_arg` 发现，只有静态保留 SHM 上的缓冲区才以 TMEM + PA 出现在 RPC 命令里，
  动态 SHM（包括 `SHM_ALLOC` 得到的）都以 RMEM + cookie 传；中介早已对 guest 隐藏保留 SHM。所以出向遇到非零 `buf_ptr`
  直接不交出（本地失败），省掉一个端口操作和一段反译。

## 验证

| 项 | 结果 |
|---|---|
| host | `optee_med_test` 479 条断言；`make host-test` rc=0（最终 head） |
| 变异 | 30 个（出向 TMEM PA、参数上限；回程取属性 / `c` / memref 的 `a` / 不取 size / `ret_origin` / 取 guest 的 `num_params`；SHM_ALLOC 不翻译 / 跳过 / 不看 ret / 对齐 / 大小 / 属性 / NONCONTIG 判断；ALLOC 对齐 / RAM / cookie 0 / 重复 cookie；按 VM 查找、`used` 位；DISABLE 释放与只在 OK 时释放；FREE 释放；超页 ALLOC；恢复时处理 ALLOC / CMD；本地与拒绝时的 PA 1；出向失败仍交出）全部被抓；评审指出的 4 个存活变异（`guest_buf_ptr` 移位、`ret_origin`、SHM_ALLOC 前的 ret 判断、回程 `n` 封顶）补测后也被抓 |
| 普通 QEMU | `test-qemu-tee` / `psci` / `dual` ALL PASS（无 OP-TEE 时 supplicant 部分不跑，`tee.txt` 不变） |
| **真实 OP-TEE**（本机 QEMU `secure=on`，TF-A v2.12 + OP-TEE 4.4.0） | 2b 的完整会话仍成功；随后向不存在的 TA 开会话：OP-TEE 依次 `RPC_ALLOC`（guest 页）→ `RPC_CMD_FS`（安全存储，回无文件）→ `LOAD_TA` 问大小 → `SHM_ALLOC`（guest 两页，经 NONCONTIG 页表）→ `LOAD_TA` 以 RMEM + guest 的 cookie 取 TA → `SHM_FREE` → `RPC_FREE`，最后以 `TEE_ERROR_SECURITY`（`0xffff000f`，签名校验）拒绝空 TA；guest 逐项核对 cookie 与属性，打印 `SVM: tee: OP-TEE asked this VM for a TA, by its RPC memory`。日志 `hv-artifacts/optee/evidence-rpc-shm.log`（及安全世界 `evidence-rpc-shm-secure.log`） |
| 门禁（head `791c9c7`，评审修正前） | host-test、`make test`（52 组 ALL PASS）、`make test-linux`、x86 SVM、VMX、RK3588 构建全部 rc=0。修正只动了 `optee_med.c` 的两处注释与 host 测试，最终 head 上重跑了 host-test 与真实 OP-TEE |

第一次真实运行时 guest 对 `RPC_CMD_FS` 回 `NOT_SUPPORTED`，OP-TEE 于是不再试 REE FS 存储、直接失败——这是 supplicant 的约定
（缺文件回 `ITEM_NOT_FOUND`），已改 guest 并写进 spec。

## 架构师评审（关卡②，R3）

独立只读审查：**approve**，无 Major。逐条核对了 guest 数据进影子的每条路径、影子数据出给 guest 的路径、槽生命周期与锁序，
spec“现状”中关于 OP-TEE 4.4.0 的说法全部在源码中确认。

| # | 级别 | 发现 | 处理 |
|---|---|---|---|
| M1 | Medium | `guest_buf_ptr` 移出 `xlate_list` 无测试（放回去测试仍过） | `rpc_load_ta` 的调用改带 NONCONTIG 参数，断言完成后 guest 拿回自己的 `buf_ptr` |
| m1 | Minor | guest 可在 RMEM 里引用 RPC 参数页的 cookie，让 TA 读写影子页；多客户端时槽复用可致跨 VM 暴露 | 单客户端无害（同 Xen）；写进 spec 的多客户端缺口 |
| m2 | Minor | SHM_ALLOC 也受 511 页（约 2 MB）上限 | `shortcut:` 注释与 spec 补上 |
| m3 | Minor | `ret_origin`、ret 判断、`n` 封顶三处未断言 | 各补一条断言 |
| m4 | Minor | 拒绝 ALLOC 时 guest 那页泄漏未写明 | spec D1 写明原因 |
| m5 | Minor | ACRN C-CU-02（单一返回） | 不改：新函数沿用本文件既有的早返回写法（校验失败即返回，拆成单出口会加深嵌套）；在此注明偏离 |
| m6 | Minor | 新的锁嵌套 `calls_lock` → `s2_op_lock` 未注明 | `shadows_take` 加一行注释 |

## 已知缺口

- Linux Service VM 上跑 `tee-supplicant` + `xtest`：需要带 OP-TEE 驱动的内核与 rootfs，另立切片。
- 多个客户端 VM 共用 OP-TEE 线程时，线程缓存的 RPC 参数页属于上一个 VM，另一 VM 的 RPC 会本地失败（安全、不可用）；
  `DISABLE_SHM_CACHE` 也可能把别的 VM 的 cookie 交给调用者。接第二个客户端时处理。
- 影子页取后不还；`VM_DESTROYED` 时不回收挂起的调用与 RPC 页（Service VM 不单独销毁）。
- RK3588 厂商 OP-TEE 尚未实测（串口权限待开）。
