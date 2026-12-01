# HV-046/ARM：Stage-2 失败回滚、块拆分与运行期改权限

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-02。归属
> [H-225](https://linear.app/jamestam/issue/H-225)（父票 HV-046 / H-209），批次 HV-Dynamic-VM。
> 依赖 HV-046/通用（H-217，已合入）。修订 [ADR-0025](../../adr/0025-stage2-allocator-and-vcpu-scoped-fault.md)
> 的“不拆块”限制。

## 问题

`s2_table.c`（HV-011 的 G6 受限范围）有三处动态 VM 用不了的限制：

1. `s2_map` 中途失败（表页耗尽、撞上已有映射）时，前面已建的叶子留着；为失败那一页新分配、却空着的表页也留着。
2. `s2_unmap` / `s2_protect` 的范围只要切进一个块（1 GB / 2 MB）就拒绝——DM 逐页撤销或改权限时，碰到启动时以
   块映射的 RAM 就做不了。
3. `s2_unmap` / `s2_protect` 遇到范围内的洞会中途返回，前半段已经改掉（不原子）。

## 设计（本片）

- **`s2_map` 原子**：失败时撤销本次调用已映射的前缀（`s2_unmap` 回收表页），并沿失败地址的路径回收空表页；
  返回原错误码。调用者看到的要么全部映射，要么什么都没变（表页数也回到调用前）。
- **先校验、再拆分、再修改**：`s2_unmap` / `s2_protect` 先走一遍范围，任何一页没映射就 `S2_EINVAL`、不动任何东西；
  然后在范围的两端拆块（`s2_split_at`），最后才清除 / 改写叶子。
- **块拆分** `s2_split_at(addr)`：`addr` 落在某个块内部时，把它换成下一级的表：1 GB 块 → 512 个 2 MB 块，
  2 MB 块 → 512 个 4 KB 页；输出地址按偏移递增，属性（MemAttr、S2AP、SH、AF、XN）逐项照抄。拆分不改变任何
  地址的翻译结果，所以拆到一半表页耗尽（`S2_ENOMEM`）时直接返回，已拆的部分保留也是正确的映射。
  `s2_map` 仍不拆块：映射到已映射的地址照旧是 `S2_EINVAL`。
- **TLBI 协议**（写进 ADR-0025 修订）：Stage-2 的结构性修改（拆块、撤销、改属性）只在目标 VM 没有 vCPU 在跑时
  进行——启动建表之前，或 `HC_VM_MEM_REGION` 要求的暂停状态——修改完成后、VM 恢复之前做一次整个 VMID 的
  `TLBI VMALLS12E1IS`（`stage2_flush_vmid`，已有）。**只要 `*flush` 被置位就要失效，失败路径也一样**
  （关卡② M1）：拆到一半耗尽、或 map 被回滚时，描述符已变形，`stage2_region_op` 不能只在成功时刷。在这个前提下块拆分不需要 break-before-make 的中间失效步骤：
  没有翻译在用这些表，旧块的 TLB 项在恢复前被清掉。`ponytail:` 运行中的 VM 若要原地改表（不暂停），必须改成
  逐项 break-before-make + 按地址的 `TLBI IPAS2E1IS`；触发条件是第一个不暂停目标就改 Stage-2 的调用者。
- **运行期改权限**：`HC_VM_MEM_REGION` 的 PROTECT 已存在；本片让它能落在启动时的块映射内部（借拆分），并在
  host 测试里固定行为。
- 选用模式：沿用 s2_table 的纯描述符算术（无寄存器、host 可测），不新增抽象。

```mermaid
flowchart TD
    U["s2_unmap / s2_protect(ipa, len)"] --> C{"整段都已映射？"}
    C -- 否 --> E1["S2_EINVAL，不改任何东西"]
    C -- 是 --> S["s2_split_at(ipa)、s2_split_at(ipa+len)"]
    S -- 表页耗尽 --> E2["S2_ENOMEM（已拆部分翻译不变）"]
    S --> M["逐叶清除 / 改写，空表页回收"]
    M --> F["*flush = true → 调用者整 VMID TLBI 后再恢复 VM"]
```

## 不做

- 运行中 VM 的原地改表（break-before-make、按地址 TLBI，见 ponytail）；`s2_map` 覆盖已有映射时拆块；
  拆分后再合并回块（一次 4 KB 的 PROTECT 会让 1 GB 块永久多占两页，直到撤销；页池是各 VM 共享的）；脏页追踪。
- **既有竞争（评审发现，交给 HV-045/通用）**：MEM_REGION 检查“目标已暂停”之后到改表完成之间没有持住暂停，
  Service VM 的另一个 vCPU 可能在这期间 RESUME 目标。HV-045 的 VM 状态机要在 MEM_REGION 期间持住暂停。

## 验收

- host `s2_test`：
  - `s2_map` 撞上已有映射与跨 1 GB 耗尽两种失败：前缀撤销、空表页回收、页池用量回到调用前。
  - 在 1 GB 块内撤销一页：拆成 L2 → L3，其余地址翻译与属性不变、只多用两页；在 2 MB 块内改一页权限：只有那一页变。
  - 范围里有洞的撤销 / 改权限：`S2_EINVAL` 且什么都没变。
  - 拆分时表页耗尽：`S2_ENOMEM`，所有地址的翻译不变。
  - 映射 / 撤销循环 100 次：页池用量回到 0。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿。
