# HSM-004a：VM 内存区间 hypercall 与 HSM 接口

> **Status:** 设计（关卡①）。日期 2026-11-29。归属
> [H-130](https://linear.app/jamestam/issue/H-130/hsm-004-内存管理接口)。
> 前置：HV-011 的 `s2_map/unmap/protect`（`arch/arm64/mmu/s2_table.c`，已合入、
> host 可测）、HV-025b 的 io_req 页面模型、XL-003 的 IPA 布局。

## 目标

让 Service VM 通过 hypercall 动态改变某个用户 VM 的 Stage-2 映射，并查询
GPA→HPA；HSM 模块提供对应 ioctl：

| 能力 | hypercall | 语义 |
|---|---|---|
| 建映射 | `HC_VM_MEM_REGION(MAP)` | `ipa..ipa+len` → `pa..pa+len`，Normal WB RW |
| 改权限 | `HC_VM_MEM_REGION(PROTECT)` | 已映射区间改 RO/RW（PA 不变） |
| 撤映射 | `HC_VM_MEM_REGION(UNMAP)` | 撤销已映射区间 |
| 查询 | `HC_VM_GPA2HPA` | 返回目标 VM 的 GPA 对应 HPA |

> 2026-12-26 补：post-launched VM 的 UNMAP / PROTECT 与 MAP 一样，只能落在 RAM 窗口或声明的 PCI MMIO 窗口内；任何 op 碰到已分配直通功能的内存 BAR（含 MSI-X 页），一律返回 `HC_EINVAL`，静态 VM 也一样。见 [HSM 映射记账](2026-12-26-hsm-map-bookkeeping.md)。

### 约束（本切片）

- 仅 Service VM 可调用；目标可以是任一 VM（含自身）。
- **目标 VM 必须处于 paused**（`vm_is_paused`）：动态改表与目标 vCPU 的并发
  访问需要跨 PE 的 TLBI + kick，本切片不做。违反返回 `HC_EBUSY`。
- 区间必须 4 KB 对齐、长度非零且 4 KB 倍数、39-bit IPA / 40-bit PA 内。
- 原子性：`s2_map` 可能中途失败，包装层必须撤销已建立的前缀（回滚），
  失败时目标 VM 的映射与调用前一致。
- 成功后做一次本 PE 的 `stage2_flush_vm()`；目标 paused 保证没有其他 PE 在跑它。
- 不持久化区间表：映射直接落在 Stage-2 表上；不合并区间、不记录历史
  （ACRN 的 region list 留到需要回放/迁移时再做）。

### 非目标

- 运行中目标的动态映射（跨 PE TLBI/kick）；触发条件：第一个需要 live 映射的
  消费者（DM-004/XL-006）。
- 区间注册表、合并、overlap 策略（overlap 由 `s2_map` 的“已映射即 EINVAL”拒绝）。
- 内存热插拔、virtio 共享内存、cache 属性切换（只支持 Normal WB 与 RO/RW）。

## ABI

```c
/* module 3 = MEM（append-only） */
#define HC_MOD_MEM      3
#define HC_VM_MEM_REGION HC_ID(HC_MOD_MEM, 0)  /* a1=vmid a2=op a3=ipa a4=pa a5=len */
#define HC_VM_GPA2HPA    HC_ID(HC_MOD_MEM, 1)  /* a1=vmid a2=gpa -> x1=hpa */

/* a2: 低 2 位 op，其余保留（0） */
#define HC_MEM_OP_MAP     0
#define HC_MEM_OP_UNMAP   1
#define HC_MEM_OP_PROTECT 2
```

- `HC_VM_MEM_REGION`：成功返回 `HC_OK`；`HC_EPERM`（非 Service）、`HC_EINVAL`
  （对齐/长度/范围/op）、`HC_EBUSY`（目标未 paused、表池耗尽、overlap）。
- `HC_VM_GPA2HPA`：未映射返回 `HC_EINVAL`，成功 `HC_OK` 且 payload 为 PA。
- HSM ioctl：`HV_HSM_IOCTL_MEM_REGION`（`_IOW`，struct {vmid, op, ipa, pa, len}）、
  `HV_HSM_IOCTL_GPA2HPA`（`_IOR`，struct {vmid, gpa} → hpa）。

## 设计

### 模块与模式

- `s2_table.c` 增加 `s2_lookup(root, ipa, &pa)`：纯描述符遍历，host 可测。
- `stage2.c` 增加 VM 级包装（结构型 Facade，复用既有 `s2_map/unmap/protect`）：

```c
int stage2_region_op(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len);
int stage2_gpa2hpa(struct vm *m, u64 gpa, u64 *pa);
```

- 包装层持 per-VM `stage2_lock`（新 spinlock；目标 paused 时无竞争，加锁是为了
  防御 HSM 多 vCPU 并发调用）。
- MAP 回滚：记录 `s2_map` 的失败点，用 `s2_unmap(ipa, mapped_prefix)` 撤销；
  `s2_unmap` 自身失败视为不可恢复，打印并返回 `HC_EBUSY`（表已损坏，目标和
  Service VM 都需重启；记录为已知限制）。
- `stage2_flush_vm()` 在包装层成功后调用一次。

### Hypercall 分发

`hypercall.c` 的表中新增两项，`HC_ROLE_SERVICE`；参数校验在 `hc_vm_mem_region`
内完成；`vm_by_id`、`vm_is_paused`、`config->mem_base/size` 之外不读 VM 内部。

### HSM 模块

`guest/hsm/` 增加两个 ioctl，复用 `hsm_hvc2`/返回码映射；不引入新线程。

### 测试

- host：`s2_lookup` 的表遍历（L1 block、L2 block、L3 page、未映射、越界）加进
  `tests/host/s2_test.c`。
- QEMU/Linux gate：`hsm_test` 增加子命令：
  - `mem-setup`（VM0）：暂停 VM1 → `MEM_REGION(MAP)` 把 VM0 RAM 的一页
    （写入 pattern 0x5A5A5A5A…）映射到 VM1 的 `0x50000000` → 恢复 VM1；
  - `mem-check`（VM1）：`ioremap(0x50000000, 4096)` 读回 pattern；`GPA2HPA`
    查询同一地址返回 VM0 的 RAM PA；断言后 `GPA2HPA` 查询自身 RAM 页。
  - `mem-teardown`（VM0）：暂停 VM1 → `UNMAP` → 恢复；VM1 不再读。
- gate 脚本顺序：VM0 `mem-setup` → VM1 `mem-check` → VM0 `mem-teardown`，然后
  继续既有 stop/poweroff 流程。
- 需要重建 initramfs 并更新 `tests/linux-gate.sha256`。

```mermaid
sequenceDiagram
    participant H0 as HSM(VM0)
    participant HV as EL2 hypercall
    participant S2 as Stage-2(VM1)
    participant G1 as VM1 guest
    H0->>HV: HC_VM_PAUSE(1)
    H0->>HV: HC_VM_MEM_REGION(MAP, ipa=0x50000000, pa=VM0RAM, len=4K)
    HV->>S2: s2_map + flush
    H0->>HV: HC_VM_RESUME(1)
    G1->>G1: ioremap(0x50000000) 读 pattern
    G1->>HV: HC_VM_GPA2HPA(1, 0x50000000)
    HV-->>G1: VM0 的 RAM PA
    H0->>HV: pause + UNMAP + resume
```

## 风险

- 动态改表后若目标未真正 paused（并发访问），TLB 与访问交错会破坏原子性；
  本切片用 `vm_is_paused` 守卫，运行中映射留作后续。
- 表池是全局 64 页，两个 VM 共享；频繁映射可能耗尽（`HC_EBUSY`），不回收
  空表以外的页。
- 0x50000000 在 39-bit IPA 内且不与 device 1 GB 块/RAM 重叠；若后续 XL-003
  重新布局需同步 `BOARD_MEM_SCRATCH_IPA`。

## 验证

- `make host-test`（s2_lookup 用例）、`make test`（既有场景不回归）。
- Linux gate：新增 mem-setup/check/teardown 连续 10 次。
- 独立复核（规格 + 代码）。

## 关卡①复核修订（2026-11-29）

复核指出以下问题，本节覆盖上文冲突处：

1. **MAP 的源地址改为调用者的 GPA**（不是 PA）：`a4 = source_gpa`，EL2 用
   调用者自己的 Stage-2 翻译成 PA 再写入目标。用户态既不需要、也拿不到 HPA；
   上文“a4=pa”作废。
2. **GPA2HPA 仅 Service VM**（表项 role 已强制）：用户 VM 查自身 GPA 也会把
   HPA 暴露给 guest，与 ADR-0026/0027 的边界冲突；VM1 的 `mem-check` 不做查询，
   由 VM0 查询 VM1 的 PA 并断言。
3. **暂停必须等到 `EXEC_QUIESCED`**（ADR-0028）：`vm_is_paused` 只是请求。
   处理函数用 `vm_pause_query()` 要求 paused && quiesced，否则 `HC_EBUSY`；
   重试由用户态（HSM）轮询完成。
4. **TLB 失效用目标 VMID**：临时写 `VTTBR_EL2` 为目标 VM 的值，
   `tlbi vmalls12e1is`（IS 广播）后恢复调用者的值；不再调用
   `stage2_flush_vm()`（它刷当前 VMID）。
5. **失效可测**：gate 的顺序是 map A → VM1 读 A → pause → unmap → map B →
   resume → VM1 读 B；第二次读必须看到 B 的内容，否则是 TLB 未失效。
6. **参数宽度**：`hypercall_dispatch` 改为接收 `const u64 a[5]`（x1..x5），
   arch 入口摊平寄存器；ADR-0022 加修订说明（身份仍只从 current_vcpu 取）。
7. **锁**：全局一把 `s2_op_lock`（表池 bitmap 是全局共享），不是 per-VM。
8. **错误码**：参数/对齐/overlap/no-split → `HC_EINVAL`；表池耗尽、回滚失败、
   目标未 quiesced → `HC_EBUSY`。
9. **本片目标不含自身**：运行中的调用者无法 paused/quiesced，self 一律
   `HC_EINVAL`。
10. **board 常量**：新增 `BOARD_MEM_SCRATCH_IPA = 0x50000000`。
11. **HSM 传参**：现有 `hsm_hvc2` 只传 2 个参数，需要新增 `hsm_hvc5`（或等价）
    并登记 x1..x5。

关系：ADR-0022（参数宽度）、ADR-0025（动态映射的目标上下文/同步/失效测试）
在实现时各加一条 2026-11-29 修订；本 spec 的“风险”一节中 PA 语义以本节为准。
