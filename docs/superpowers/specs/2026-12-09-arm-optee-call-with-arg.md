# ARM OP-TEE 中介层 · 第 2b 片：`CALL_WITH_ARG` 影子参数翻译

> 2026-12-09。**来源**：路线图 HV-010/ARM-b（Jira HV-34）。**风险**：R3——第一次让 guest 给出的地址经翻译后到达 OP-TEE；
> 翻译错一处，Service VM 就能让 OP-TEE 读写 hypervisor 或别的 VM 的内存。**时间盒**：1 个工作日。

## 选题与切分（架构师裁定）

第 1 片拒绝一切带内存的调用，2a 片让 Service VM 成为 OP-TEE 的合法客户端。本片让 Service VM **能真正打开会话并调用**：
`CALL_WITH_ARG` 与 `RETURN_FROM_RPC`。照 Xen `arch/arm/tee/optee.c` 的做法：参数结构拷进 hypervisor 自己的影子页，
其中每个 guest 地址按页翻译成 PA 并确认是该 VM 自己的可写 RAM；OP-TEE 只看见影子页，guest 事后改自己的页也改不了 OP-TEE 读到的地址。

RPC 共享内存（`RPC_ALLOC` / `RPC_FREE` / `RPC_CMD`，OP-TEE 向正常世界要内存、让正常世界替它做事，如从文件系统加载 TA）
是第 2c 片：本片在 EL2 本地回答 `RPC_ALLOC` 为“分配失败”，OP-TEE 走它自己的失败路径。所以本片之后能用的是伪 TA（PTA）与内嵌 TA，
不能从 REE 文件系统加载 TA。

## 现状（读代码核实）

- `s2_lookup` 返回任何映射（含设备与只读）；没有“是不是本 VM 的可写 RAM”的查询。
- EL2 访问 guest RAM 用 `cpu_arch_map_ram`（每 pCPU 一个窗口，一次一段）；EL2 自己的镜像是恒等映射，`.bss` 的 VA 即 PA。
- 能力过滤只放出 UNREGISTERED / DYNAMIC_SHM / MEMREF_NULL：Linux 驱动于是不用预留共享内存、不用 `CALL_WITH_RPC_ARG`，
  参数以 RMEM（已注册共享内存的 cookie）传，注册时用一个 `TMEM | NONCONTIG` 页表参数（`REGISTER_SHM`）。

## 决定

- **D1 端口（Strategy 的延伸）**：`optee_mediate(x, vm_id, port)`，`struct optee_port` 三个回调：转发、
  `ram_pa(vm, ipa, &pa)`（该页须是本 VM 的可写 Normal-WB RAM）、`copy(vm, ipa, buf, len, to_vm)`（一页之内）。
  arm64 胶水在 `vmexit.c`：`stage2_ram_gpa2hpa` + `cpu_arch_map_ram`。host 测试用一块假 guest 内存实现同一端口。
- **D2 RAM 判定在 Stage-2 叶子上做**：新增 `s2_lookup_ram`——与 `s2_lookup` 同一次遍历，另要求叶子 MemAttr 为 Normal-WB
  （含 FWB 的 WB 编码）且 S2AP 可读写。设备、NC、只读、未映射一律拒绝。
- **D3 影子槽**：`OPTEE_CALLS` = 2 个静态槽，每槽一页参数 + 一页页表，页对齐放在 `.bss`（PA = VA）。槽状态 FREE / RUNNING / SUSPENDED，
  一把自旋锁只保护状态变化，不跨 SMC 持有。槽满回 `ETHREAD_LIMIT`（Linux 会等待重试）。取 2：本机 OP-TEE 构建 `CFG_NUM_THREADS=2`，
  多于线程数的调用只能等，guest 收到 `ETHREAD_LIMIT` 也是同样地等；而 `linux_smmu` 构建的镜像到 Service VM RAM（`0x40200000`）
  只剩约 35 KB，8 个槽（64 KB）门禁里链接失败，4 个加上对齐也放不下。
  `shortcut:` 槽在镜像里、每次调用至多 1 个 NONCONTIG 参数、每个至多 511 页（2 MB）——OP-TEE 线程更多时把影子页改从页池取，
  注册更大的缓冲区时链接多张页表页（已由 [页表页链](2026-12-13-arm-optee-list-chain.md) 补上，至多 `OPTEE_LIST_PAGES` = 4 张）。
- **D4 参数翻译规则**（任何一条不满足：不转发，回 `EBADADDR`）：
  - 参数结构：`(ipa & 0xFFF) + 32 + 32 × num_params ≤ 4096`（不跨页），所在页是 RAM；
  - VALUE、RMEM、NONE：原样（RMEM 的 cookie 由 OP-TEE 按客户端分区核对）；
  - TMEM 不带 NONCONTIG：只允许 `buf_ptr == 0`（MEMREF_NULL）；
  - TMEM 带 NONCONTIG：页表页 IPA 页对齐、每个页项页对齐且是 RAM，逐项译成 PA 写进影子页表（next 置 0），
    `buf_ptr` 改为影子页表 PA | 原页内偏移；
  - 属性只认类型低 8 位、META、NONCONTIG（仅 TMEM）、cache 字段；其他位或未知类型拒绝。
- **D5 结果回写**：OP-TEE 返回 OK 时把影子整份写回 guest 的参数页，只把 NONCONTIG 参数的 `buf_ptr` 恢复成 guest 原值——
  OP-TEE 的输出（ret、ret_origin、session、VALUE 输出、内存参数的 size）随之回去，PA 不外泄。其他返回码只回 x0。
- **D6 RPC**：转发后循环——`RPC_ALLOC` 本地回 PA = 1、cookie = 0 继续（不对齐，OP-TEE 在映射任何东西前就拒绝；
  PA 0 若被 OP-TEE 登记为非安全 DDR 会真被映射成 RPC 参数页，RK3588 的 DRAM 从 0 开始）；`RPC_FREE` 及其他非中断 RPC
  本地直接恢复；`RPC_FOREIGN_INTR` 把槽记为 SUSPENDED（OP-TEE 线程号 a3）并把 x0–x3 交给 guest。guest 的 `RETURN_FROM_RPC`
  按“同一 VM + a3”找 SUSPENDED 槽，找不到本地回 `ERESUME`，找到则只带 a3 恢复（中断之后 OP-TEE 只读 a3）。
  `0xFFFFFFFF`（UNKNOWN_FUNCTION）不是 RPC。
  `shortcut:` 本地回答的 RPC 循环不计数——结束它的是 OP-TEE（可信）；RPC 内存翻译、guest 参与之后要加上界。

### 设计模式对照

沿用 Proxy（保护代理）+ 回调注入；把单个回调扩成端口结构（Strategy 的一组操作），因为翻译需要读写 guest 内存，
而这部分要在 host 上测。影子槽是对象池（Object Pool 的最小形态，固定大小数组）。没有照 Xen 引入 `tee_mediator_ops`（只有一种 TEE）。

## 验收

- host：`optee_med_test` 用假 guest 内存与理解影子的假固件：VALUE/RMEM 原样、NONCONTIG 逐页翻译且 PA 不回写、
  每条拒绝规则各一例且不转发、`RPC_ALLOC` 本地失败、`FOREIGN_INTR` 挂起后用错线程号得 `ERESUME`、对线程号恢复后回写、
  槽满 `ETHREAD_LIMIT`、`0xFFFFFFFF` 不当 RPC；`s2_test` 覆盖 `s2_lookup_ram` 对 WB / FWB-WB / 设备 / NC / 只读 / 未映射。
- QEMU（`make test`）：`tee` guest 用 UART 地址、跨页、页表项指向设备三种参数得 `EBADADDR`；`RETURN_FROM_RPC` 未知线程得 `ERESUME`；
  合法参数被转发（普通 QEMU 回 NOT_SUPPORTED）。
- 真实 OP-TEE（本机 `hv-artifacts/optee/`，不在门禁）：同一 guest 注册两页共享内存、向设备枚举 PTA 开会话、以 RMEM 调用、关会话、注销；
  每步 SMC 回 OK，ret 为 0（调用一步也接受 `TEE_ERROR_SHORT_BUFFER`：缓冲区比 PTA 的列表小时的正常回答），并打印
  `SVM: tee: OP-TEE session opened, invoked, closed`（这一行只有真实 OP-TEE 下出现，不在 `tee.txt`）。
  该 guest 的 RAM 是 IPA = PA，所以这里看不出“翻译过”；翻译由 host 测试（假 RAM 的 PA ≠ IPA）证明。
- 门禁：`make host-test`、`make test`、`make test-linux`、x86 SVM / VMX、RK3588 构建。

## 关卡②

独立评审（只读 subagent，REVIEW.md R3）：**request changes（小）**，无 Major；对照 OP-TEE 4.4.0 核实没有 guest 值不经翻译与 RAM 检查就成为
OP-TEE 的 PA：类型掩码、FMEM 与 RMEM 同值、未知位、NONCONTIG 只许 TMEM、原始 TMEM 只许 NULL、参数结构与页表读取不跨页；
NONCONTIG 页数算法与 `msg_param_mobj_from_noncontig` 一致、≤ 511 页时不读 next、残留的旧页表项不会被读到；
回写的字节全部来自 guest 或 OP-TEE 的 `copy_out_param`（ret / session / value / size），`buf_ptr` 已恢复；
挂起槽只在锁内按同一 VM + 线程恢复；`s2_lookup_ram` 只认编码器会产生的两种 WB 编码与 S2AP=11；
Service VM 只能映射它自己拥有的 PA（`hypercall.c`），OP-TEE 拿到的范围不超过 guest 自己可写的范围。处理：

| 项 | 问题 | 处理 |
|---|---|---|
| Md1 | 两次读之间 guest 改大 `num_params` 的重钉没有测试（删掉它测试仍过） | host 用例 `std_race`；变异确认被抓 |
| Md2 | “无内存”回 PA 0，若 OP-TEE 把第 0 页登记为 NS DDR 会被映射（RK3588 DRAM 从 0 起） | 改回 PA 1（D6）；断言 |
| m3 | 留存的 a1/a2 是死状态：中断之后 OP-TEE 只读 a3 | 删除，只带 a3 恢复 |
| m4 | 本地 RPC 循环无上界（ACRN C-ST-03） | `shortcut:` 注明上界来自 OP-TEE 与升级时机 |
| m5 | 两处循环体无大括号（C-ST-02） | 补上 |
| m6 | 回写失败被静默忽略 | 注释：入口时已是 RAM，只有 guest 自己中途取消映射时丢失它自己的输出 |
| m7 | 门禁证明不了真实会话 | 真实 OP-TEE 证据写进报告（见验收）；RK3588 / 真实 cache 列为硬件缺口 |
| m8 | spec 说 ret 全为 0，guest 接受 SHORT_BUFFER | 验收条目改写 |
| m9 | 未记的缺口 | 见下节 |
| m10 | host 规则缺 spinlock 头文件依赖 | 补上 |

门禁第一次运行发现两处（评审后、合入前）：`linux_smmu` 镜像越界（槽数改为 2，见 D3）；`test-qemu-psci` 用 `CALL_WITH_ARG` 作为
“yielding Trusted OS 调用走 smc 路由”的样本，现在它被中介处理，改用仍被拒绝的 `CALL_WITH_REGD_ARG`（`0x32000002`）。

## 已知缺口

- 挂起的槽在 VM 消失时不回收（需要 `VM_DESTROYED`；今天唯一的客户端 Service VM 从不被重建）。
- OP-TEE 对 `RETURN_FROM_RPC` 回非 RPC 的错误（如 `ENOTAVAIL`）时槽被释放，若 OP-TEE 的线程仍挂着则它只能等 OP-TEE 自己回收。
- 注册的共享内存在调用结束后仍以 PA 留在 OP-TEE：只在 Service VM 的 PA 集合静态不变时安全；Xen 用页引用钉住。
  Service VM 的 RAM 一旦能被回收或改映射，就要配上钉页或在回收前 `UNREGISTER`。
- 真实 OP-TEE 只在本机环境验证；RK3588 原厂 OP-TEE 3.13 与真实 cache 行为未验证。

## 不做

RPC 共享内存（2c）；`CALL_WITH_REGD_ARG` / `CALL_WITH_RPC_ARG`（能力过滤已不让 Linux 用）；`VM_DESTROYED`；
Service VM 以外的客户端；Linux Service VM 上跑 `xtest`（需要 2c 才能加载 TA）。
