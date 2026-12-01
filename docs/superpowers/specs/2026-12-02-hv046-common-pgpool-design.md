# HV-046/通用：页表页池扩容与每 VM 映射登记

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-02。归属
> [H-217](https://linear.app/jamestam/issue/H-217)（父票 HV-046 / H-209），批次 HV-Dynamic-VM（时间盒至 2027-01-03）。

## 问题

- 二级页表的页池（`s2_pool`）是 64 页的固定池，代码虽然与架构无关，却放在 `arch/arm64/mmu/`，AMD NPT /
  Intel EPT 没法复用；也没有“用了多少页”的计数，HV-045 的“create → destroy 100 次不泄漏”无从断言。
- 没有记录“每个 VM 映射了哪些区间”，VM 销毁时的回收、重映射、以后的 IOMMU 同步都要它。

## 设计（本片）

- **通用页池** `hypervisor/common/mm/pgpool.c`、`include/pgpool.h`：`struct pg_pool`、`pg_pool_init / alloc /
  free / used`。从 `s2_table.c` 原样搬出（位图分配、分配时清零、非本池或越界的页拒收），加两点：
  - `used` 计数；重复释放（位已清）不再改动任何状态。
  - 容量上限 `PG_POOL_PAGES` 来自配置 `CONFIG_PGTABLE_POOL_PAGES`，默认 **256 页（1 MB）**，取代 64。
    `ponytail:` qemu_virt 上 EL2 映像 + BSS + 栈必须落在 `0x40200000` 以下（从 `0x40080000` 起 1.5 MB，链接脚本
    断言；评审实测 SVM 配置剩约 312 KB，上限约 330 页），所以先到 1 MB；要更大时把页池移出映像（板级保留区或启动时从 RAM 划出），触发条件是动态 VM 的映射撑满它。
  - 分配失败一直是返回 NULL / `S2_ENOMEM`、VM 不启动（不 panic），保持不变。
- **ARM 侧**：`struct s2_pool` → `struct pg_pool`、`s2_pool_*()` → `pg_pool_*()`、`S2_POOL_PAGES` →
  `PG_POOL_PAGES`，机械替换；页池内存仍由 `stage2.c` 持有（由 arch 决定放哪）。
- **每 VM 映射登记** `hypervisor/common/vm/vm_memmap.c`、`include/vm_memmap.h`：按 GPA 有序的定长数组
  （`VM_MEMMAP_MAX` = 64 段）。
  - `vm_memmap_add(gpa, pa, len, attr)`：与已有段重叠或参数非法返回 -1，满了返回 -2；GPA 与 PA 都连续且属性
    相同的相邻段自动合并。
  - `vm_memmap_remove(gpa, len)`：区间必须整段已登记（可跨多段），中间切开需要的新段放不下返回 -2，不改动。
  - `vm_memmap_protect(gpa, len, attr)`：同上的整段要求，改属性，必要时切分、之后再合并。
  - `vm_memmap_lookup(gpa, &pa, &attr)`、`vm_memmap_bytes()`。
  - 本片只交付数据结构与 host 测试（票的验收即如此）；接入 `HC_VM_MEM_REGION` 与 VM 销毁的回收在 HV-045/通用
    （它是第一个使用者），在那之前 `struct vm` 不加字段。
- 选用模式：沿用现有的位图分配器（不引入 buddy / slab）；登记是普通的有序区间表，不引入区间树。

```mermaid
classDiagram
    class pg_pool {
        +void *pages
        +u32 npages
        +u32 used
        +bitmap
        +pg_pool_init() alloc() free() used()
    }
    class s2_table {
        <<arm64>>
        s2_map / s2_unmap / s2_protect
    }
    class vm_memmap {
        +vm_memrange r[64]
        +u32 n
        +add() remove() protect() lookup() bytes()
    }
    s2_table --> pg_pool : 表页
    vm_memmap ..> s2_table : HV-045 起：每次映射变化同步登记
```

## 不做

- ENOMEM 回滚、块拆分、运行期 protect 的 ARM 实现（HV-046/ARM）；把登记接进 MEM_REGION / 销毁（HV-045/通用）。
  **交给 HV-045 的注意点**：表满时 `vm_memmap_protect` 按“切分前”计数，可能保守地返回 -2（例如对子区间重设
  相同属性）；调用方不应把它当致命错误，或属性未变时跳过调用。
- 页池移出 EL2 映像（见上 ponytail）；脏页追踪。

## 验收

- host `pgpool_test`：初始化校验（零页、超上限、未对齐）、分配清零、耗尽返回 NULL、`used` 计数、释放后复用、
  重复释放与外来指针无副作用。
- host `vm_memmap_test`：增（合并 / 不合并 / 重叠 / 满）、删（整段、跨段、中间切开、未登记、切开放不下）、
  改属性（切分与再合并）、查、总字节数。
- `s2_test`、`stage2_build_test` 随改名通过；`make host-test`、`make test`、`make test-linux`（3 次）全绿；
  `make test-x86-stub` 通过。
