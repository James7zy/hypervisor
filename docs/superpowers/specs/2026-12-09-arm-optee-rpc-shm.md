# ARM OP-TEE 中介层 · 第 2c 片：RPC 共享内存

> 2026-12-09。**来源**：路线图 HV-010/ARM-b（Jira HV-34）。**风险**：R3——OP-TEE 经 RPC 向正常世界要内存、把物理地址交给 guest，
> 两个方向都过 hypervisor。**时间盒**：1 个工作日。

## 选题与切分（架构师裁定）

2b 片之后 Service VM 能用伪 TA / 内嵌 TA，但 OP-TEE 的 RPC 内存请求被本地回“无内存”，所以 TA 不能从 REE 文件系统加载，
Linux 上的 `tee-supplicant` / `xtest` 用不了。本片照 Xen 把三类 RPC 交给 guest 处理并做两向翻译：

- `RPC_ALLOC`：OP-TEE 要一页放 RPC 参数。guest 分配后，hypervisor 给 OP-TEE 的是**自己的影子页**，guest 的页只在每次
  `RPC_CMD` 前后由 hypervisor 拷贝。
- `RPC_CMD`：影子 → guest 时原样拷贝（OP-TEE 不在其中放 PA，见现状）；guest → 影子时只取结果字段，
  `SHM_ALLOC` 命令的结果（guest 交出的缓冲区）按 2b 的规则逐页翻译。
- `RPC_FREE` 与 `DISABLE_SHM_CACHE`：释放对应的影子页。

## 现状（读代码核实）

- OP-TEE 4.4.0：每个线程懒分配一个 RPC 参数页（`thread_rpc_alloc_arg`，大小为 4 个参数，要求页对齐、≤ 一页），缓存在线程里，
  `DISABLE_SHM_CACHE` 逐个以 a1:a2 交回 cookie；`get_rpc_arg` 每次清零并把 `ret` 预置为 `TEE_ERROR_GENERIC`。
- RPC 命令的内存参数（`get_rpc_arg`）：只有静态保留 SHM（`CORE_MEM_NSEC_SHM`）上的缓冲区以 TMEM + PA 传；动态 SHM——包括
  `SHM_ALLOC` 得到的缓冲区（`rpc_shm_mobj_alloc` / `msg_param_mobj_from_noncontig` 都建 `reg_shm`）——以 RMEM + cookie + 偏移传。
  中介已对 guest 隐藏保留 SHM（`GET_SHM_CONFIG` 回 `ENOTAVAIL`、能力位去掉 `RESERVED_SHM`），所以发给 guest 的 RPC 命令里
  TMEM 只会是空 memref（`buf_ptr` = 0）。
- `SHM_ALLOC` 的结果由 OP-TEE 在恢复时立即读取并拷走页表（`get_rpc_alloc_res` → `msg_param_mobj_from_noncontig`）：
  只认 `num_params == 1`、`TMEM_OUTPUT`（可带 NONCONTIG）。
- Service VM 的 RAM 不是恒等映射（Linux 布局 IPA `0x40000000` ← PA `0x80000000`）。

## 决定

- **D1 RPC 参数影子池**：`OPTEE_CALLS` 个页（与线程数一致，每线程缓存一个），记录 {VM、cookie、guest IPA}。`RPC_ALLOC` 交给 guest；
  恢复时 guest 的 IPA 须页对齐且是该 VM 的可写 RAM、请求大小 ≤ 一页、池有空位，才把影子页 PA 与 guest 的 cookie 交给 OP-TEE；
  否则回“无内存”（PA 1，同 2b）且 cookie 给 0：OP-TEE 对 cookie 0 不发 `RPC_FREE`。代价是 guest 那一页不会被释放（只在
  guest 自己答错时发生）；若回 guest 的 cookie，重复 cookie 的拒绝会让 `RPC_FREE` 释放掉另一个仍在用的槽。`RPC_FREE` 先释放再交给 guest；`DISABLE_SHM_CACHE` 返回 OK 时按 a1:a2 释放。
- **D2 `RPC_CMD` 出向（影子 → guest）**：按 (VM, cookie) 找影子，头部与参数原样拷到 guest 页；参数个数取 OP-TEE 写的值并以
  `MSG_MAX_PARAMS` 与一页封顶。TMEM 的 `buf_ptr` 非零就是一个 PA，不交给 guest：本地恢复，影子 `ret` 保持 OP-TEE 预置的
  `TEE_ERROR_GENERIC`。找不到影子或拷贝失败同样本地恢复。不做反向（PA → IPA）翻译：没有合法的输入需要它。
- **D3 `RPC_CMD` 入向（guest → 影子）**：只取 `ret`、`ret_origin`，以及按**影子里 OP-TEE 自己写的**参数类型取输出：VALUE 输出取 a/b/c，
  内存参数取 size。`num_params`、属性、`buf_ptr` 不从 guest 取。唯一例外 `SHM_ALLOC`：参数 0 取 guest 的 TMEM_OUTPUT（可带 NONCONTIG），
  NONCONTIG 页表译进该调用槽的页表影子页（OP-TEE 在这次恢复里就拷走；调用本身的页表在进入时已被 OP-TEE 拷走），
  连续缓冲区须页对齐且不超过一页（OP-TEE 自己的规则）；不合格则 `ret` 置 `TEE_ERROR_OUT_OF_MEMORY`。
  任何一步拷贝失败，`ret` 置 `TEE_ERROR_GENERIC`。
- **D5 影子页改从 Stage-2 页池取（取代 2b 的 D3“放在 `.bss`”）**：RPC 参数页再加 8 KB 后，`linux_smmu` 镜像又越过
  `0x40200000`（只剩约 14 KB）。镜像里能挪的只有各子系统自己的页池，没有通用分配器；于是端口加第四个操作 `page()`，
  由 `stage2_page_take()`（持 `s2_op_lock` 从 Stage-2 表页池取一页，永不归还；EL2 镜像 1:1 映射，地址即 PA）提供。
  `3 × OPTEE_CALLS` 页在**第一次 std 调用**时取齐（锁内逐个补缺，池不够就回 `ENOTAVAIL`、下次再补，不泄漏）；
  不在注册时取：普通 QEMU 上 OP-TEE 不在、注册失败，`make test` 的拒绝用例就跑不到。没有 OP-TEE 客户端的系统
  （Linux 门禁）一页不占；镜像反而比 develop 小 16 KB（`linux_smmu` 余量 14 KB → 26 KB）。代价：OP-TEE 在用时 Stage-2
  池少 6 页（`linux_smmu` 共 192 页）。
- **D4 挂起的原因**：调用槽记下交给 guest 的是哪种 RPC，恢复时据此读 guest 的寄存器（`RPC_ALLOC` 的 a1:a2、a4:a5）。
  其他 RPC 恢复时不取 guest 寄存器。

### 设计模式对照

沿用端口（Strategy 组）与对象池；端口加一个 `page()` 操作（D5），不另造分配器。没有为 RPC 另造状态机对象：调用槽多一个“挂起原因”字段即可（State 的最小形态）。

## 验收

- host：假 guest RAM（PA ≠ IPA）+ 会发 RPC 的假 OP-TEE：ALLOC 给影子页且 cookie 透传、非 RAM / 不对齐 / 池满回 PA 1；
  CMD 出向原样拷贝、TMEM 带 PA 时本地恢复；入向只取输出字段、guest 改不了 OP-TEE 的属性与 `buf_ptr`；SHM_ALLOC 的页表翻译与拒绝；
  FREE 与 DISABLE_SHM_CACHE 释放影子；按 VM 隔离 cookie。
- 真实 OP-TEE（本机）：guest 当最小 supplicant——向不存在的 TA 开会话，OP-TEE 依次 `RPC_ALLOC`、安全存储查找
  （`RPC_CMD_FS`，guest 照无文件的 supplicant 回 `ITEM_NOT_FOUND`；回 `NOT_SUPPORTED` 会让 OP-TEE 不再试 REE FS）、`LOAD_TA`（问大小）、
  `SHM_ALLOC`、`LOAD_TA`（缓冲区以 guest 自己的 cookie 引用）、`SHM_FREE`，最后因 TA 签名不对而失败；guest 逐步核对。
- 门禁：`make host-test`、`make test`、`make test-linux`、x86 SVM / VMX、RK3588 构建。

## 不做

Linux Service VM 上跑 `tee-supplicant` + `xtest`（需要带 OP-TEE 驱动的内核与 rootfs，另立切片）；Service VM 以外的客户端；
`VM_DESTROYED` 时回收影子；多个客户端 VM 共用 OP-TEE 线程时缓存的 RPC 参数页（线程缓存的是上一个 VM 的 cookie，
另一 VM 的 RPC 会本地失败——安全但不可用，接入第二个客户端时处理）；同在多客户端时：OP-TEE 以 guest 的 cookie 把 RPC 参数页
登记进 `reg_shm_list`，guest 可在 RMEM 参数里引用这个 cookie，让 TA 读写影子页，而 `RPC_FREE` 释放槽时 OP-TEE 未必已放下所有引用，
槽被别的 VM 复用就成了跨 VM 暴露（单客户端时那页只有本 VM 的 RPC 数据，无害；Xen 同样）——届时按 VM 分槽或延迟复用；
`SHM_ALLOC` 缓冲区同 2b 的页表上限（511 页，约 2 MB，更大的 TA 加载失败，`shortcut:`）。
