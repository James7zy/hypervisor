# OP-TEE 中介层：Service VM 以外的客户端（ARM）：设计与切片

HV-010/ARM-b（Jira HV-34）。

## 范围决定（2026-12-11）

- **本票原定范围**：让 Service VM 当 OP-TEE 的唯一客户端。这部分在 QEMU 上已经做完：
  - 2a：登记；
  - 2b：`CALL_WITH_ARG`；
  - 2c：RPC 共享内存；
  - xtest 预演 134/138。

  它的验收要在 RK3588 上做，而板子按用户要求暂不使用。
- **扩大范围**：让 Service VM 以外的 VM 也能当客户端。理由：
  - 这是能在 QEMU 上验证的 ARM 工作里剩下的最后一项。
  - ACRN 给 User VM 提供 TEE，Xen 给 domU 转发 OP-TEE，功能对齐需要它。
- **记录**：按 CLAUDE.md，扩大范围的决定写进本 spec 和 HV-34 的评论（10431）才算数。不新建 Jira issue。
- **时间盒**：两片合计 1.5 天。到期没做完的部分记成已知缺口。

## 已核实的事实（OP-TEE 4.4.0 源码）

- **每个 guest 分区有自己的 `.data/.bss`**：`core/arch/arm/kernel/virtualization.c` 为每个分区映射一份，并从只读原件复制 `.data`。
  - `threads[]` 定义在 `core/kernel/thread.c` 的普通 `.bss` 里，所以 OP-TEE 线程也是每个 guest 各一套。
  - 线程缓存的 RPC 参数页（`thr->rpc_arg`，`CFG_PREALLOC_RPC_CACHE=y`）因此也按 guest 隔离。
  - `DISABLE_SHM_CACHE` 是快速调用，先 `virt_set_guest` 再执行，只会交回调用者自己的 cookie。
- **更正 2c spec 的已知缺口**：2c 说“多个客户端 VM 共用 OP-TEE 线程时，线程缓存的 RPC 参数页属于上一个 VM”。上面的事实说明这种情况不会发生。
- **中介层原来的问题**：`calls[]`、`rpc_args[]` 和影子页是全局池。
  - 一个 VM 的挂起调用能占满所有槽，另一个 VM 只能收到 `ETHREAD_LIMIT`。
  - 槽和影子页会在 VM 之间复用，上一个 VM 留在里面的数据会暴露给下一个。
- **`VM_DESTROYED`**（`0xB200000E`）：`virt_guest_destroyed` 把分区标记为关闭，引用数归零后释放分区，挂在它上面的线程随分区一起消失。
- **`VM_CREATED` 不查重**：同一个号登记两次会建第二个分区，泄漏第一个（2a 已记录）。

## 设计

- **D1 每个 VM 一套表**：
  - `calls`、`shadow`、`rpc_args`、`rpc_shadow`、`shadows_ready` 都按 `vm_id` 加一维，大小 `CONFIG_NR_VMS`。每个 VM 有 `OPTEE_CALLS` 个槽，即 OP-TEE 每个分区的线程数。
  - 影子页在该 VM 第一次标准调用时取，取后不还。同一个 VM 号以后再用时继续用这些页。
  - `vm_id` 超出范围时，`optee_mediate` 拒绝，`optee_vm_created` 回 `ENOTAVAIL`。
- **D2 登记只发一次**：`clients[vm_id]` 记录 OP-TEE 已接受的客户端。
  - `optee_vm_created` 对已登记的 VM 不再转发，直接回 OK。
  - 只在 OP-TEE 回 OK 时记为客户端。
- **D3 `optee_vm_destroyed(vm_id, fwd)`**：
  - 只对已登记的客户端，以客户端 0（hypervisor）的身份发 `VM_DESTROYED`。
  - 然后在 `calls_lock` 内：所有槽回到 FREE，RPC 页的记录清空，影子页清零。
  - 由 `vm_arch_destroy` 在最前面调用，这时 VM 的内存还没有还回去。VM 已经不在运行（ADR-0037），所以它没有正在进行中的调用。
- **D4（第 2 片）谁能当客户端**：给 VM 加一个“TEE 客户端”标志。
  - 创建时发 `VM_CREATED`；`smc_route` 放行它的 Trusted OS 调用。
  - 静态 VM 被 hypervisor 重启时，要先 `VM_DESTROYED` 再 `VM_CREATED`。
  - 需要修订 ADR-0017“TEE 调用只来自 Service VM”的规则。

## 设计模式（按 CLAUDE.md 先查 GoF）

- **不新增结构**：按 VM 分表只是把已有的表加一维；生命周期接口沿用 2a 的 `optee_vm_created` 形式，加一个对称的 `optee_vm_destroyed`。
- **不采用的模式**：为 TEE 生命周期单独做一个 Observer 或钩子表。目前只有 OP-TEE 一种 TEE，`vm_arch_create` / `vm_arch_destroy` 直接调用就够了。等出现第二种 TEE 时再改。

## 切片

### 第 1 片：按 VM 分槽，销毁时回收（本片）

- **代码**：
  - `optee_med.c` / `.h`：D1、D2、D3。
  - `vm.c`：`vm_arch_destroy` 先调 `optee_vm_destroyed`。不是客户端的 VM 什么都不发生。
  - 本片里唯一的客户端仍是 Service VM，它不会被单独销毁，所以运行时行为不变。
- **测试**：`optee_med_test` 新增 `clients()`，断言以下行为：
  - VM0 的槽全部挂起时，VM2 仍有自己的槽和影子页；
  - `VM_CREATED` 只发一次；
  - 对非客户端，`VM_DESTROYED` 不发；对客户端只发一次，以客户端 0 发出，x1 = 3；
  - 销毁后 VM2 的挂起调用恢复不了，RPC cookie 可以重新用，影子页已清零，VM0 的调用不受影响；
  - VM2 之后还能再调用；
  - `vm_id` 越界时拒绝。

  去掉擦除、不释放槽、槽退回全局、重复登记、不清 RPC 记录，这 5 个变异都会让测试失败（已确认）。
- **门禁**：`gates.sh` 全套；本机 OP-TEE QEMU 环境的正向检查（`svm-tee`：`[hv] optee: VM0 registered`、没有 `CHECK FAILED`）。

### 第 2 片：TEE 客户端标志与正向验收

- D4 与 ADR-0017 修订；在 OP-TEE QEMU 环境里，第二个 VM 能开会话，销毁后再创建也能用。

## 不做

- 一个 VM 的调用数超过 OP-TEE 每个分区的线程数：照旧回 `ETHREAD_LIMIT`，由 guest 重试。
- 影子页在 VM 销毁后不还回页池：同一个 VM 号以后还会用到。总量是 `CONFIG_NR_VMS × OPTEE_CALLS × 3` 页。
