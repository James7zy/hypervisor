# HV-046/通用：共享页表页池与每 VM 映射登记

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-hv046-common-pgpool.md)，设计见
> [spec](../superpowers/specs/2026-12-02-hv046-common-pgpool-design.md)。

## 做了什么

- `common/mm/pgpool.c`（`pg_pool_*`）：从 arm64 的 `s2_table.c` 原样搬出的位图页池，加已用计数、重复释放保护；
  容量 `CONFIG_PGTABLE_POOL_PAGES`，默认 256 页。arm64 的 Stage-2 改用它。
- `common/vm/vm_memmap.c`：每 VM 的映射登记（GPA 区间 → PA、属性），有序、自动合并，删除 / 改属性会切分。
  本片只交付数据结构，HV-045 接进 VM 生命周期。

## 怎么用

```c
struct pg_pool pool;
pg_pool_init(&pool, mem, npages);          /* mem 4 KB 对齐 */
u64 *t = pg_pool_alloc(&pool);             /* NULL：耗尽 */
pg_pool_free(&pool, t);
assert(pg_pool_used(&pool) == 0);          /* HV-045 的泄漏检查 */

struct vm_memmap m = { 0 };
vm_memmap_add(&m, gpa, pa, len, attr);     /* -1 非法/重叠，-2 满 */
vm_memmap_remove(&m, gpa, len);            /* 必须整段已登记 */
```

```mermaid
flowchart LR
    A["add 0x1000"] --> M1["[0x1000,+1]"]
    C["add 0x3000"] --> M2["[0x1000,+1] [0x3000,+1]"]
    B["add 0x2000（桥接）"] --> M3["[0x1000,+3]"]
    M3 -->|"remove 0x2000"| M4["[0x1000,+1] [0x3000,+1]"]
```

## 怎么排查

- `stage2: table pool init failed`：`CONFIG_PGTABLE_POOL_PAGES` 超过上限或为 0。
- 链接报 `HV overlaps SVM RAM backing`：页池太大，qemu_virt 上映像 + BSS + 栈要在 `0x40200000` 以下（上限约 330 页）。
- `vm_memmap_*` 返回 -2：登记表满（64 段）；改属性在表满时可能保守拒绝。

## 为什么这样做

- 页池代码本来就与架构无关，放进 common 后 AMD NPT / Intel EPT 直接复用；描述符算术仍在 arch。
- 登记用有序定长数组：DM 逐页建映射，合并后段数很少；满了再换树。
