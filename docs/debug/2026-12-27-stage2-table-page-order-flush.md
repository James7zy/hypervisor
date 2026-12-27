# Stage-2：表页先挂后写、还页不失效

两处都在 `mmu/s2_table.c`，读代码时发现，由 [Stage-2 并发测试](../superpowers/specs/2026-12-27-stage2-race-test.md)复现。
真机上没有观察到过；下面写“可能”的地方是推断。

## 1. 新表页的内容可能晚于指向它的表项（0403d314）

**现象**：TSan 在 `link_order_cpu`、`link_order_smmu` 里报竞争，修复前各 5/5 失败。

**原因**：
- `s2_child` 先从池里取页并清零，再用普通写挂到父表项；`s2_split_entry` 先填 512 项再挂。两步之间没有次序保证。
- 改 CPU 的表时没有后果：VM 不在运行，收尾的 TLBI 会清掉推测走表的结果。
- SMMU 域不同：VM 暂停时设备还可能在 DMA。SMMU 可能先看到新表项，再读到表页的旧内容。拆掉的域还页时不清零，旧内容可能是别的 VM 的叶子。

**修复**：表项一律用 store-release 写（`s2_set`）。它对 SMMU 走表是否足够是推断，依据和备选做法见 spec。

## 2. MAP 耗尽表页，还了页却不失效（81b7c135）

**现象**：`enomem_walk` 报 “I2: table page … handed out while pCPU2 still walks VMID 3's … through it”，接着 VM2 用 VM3 的表翻译。修复前 5/5 失败。

**原因**：`s2_map` 的第一个叶子要新建 L2 和 L3，池里只剩一页。L2 挂上了，L3 分不到，L2 又还回池。这时还没有写过叶子，`*flush` 仍是 false，`stage2_region_op` 就不做 TLBI。

```mermaid
sequenceDiagram
    participant S as Service VM（MEM_REGION）
    participant T as s2_table / 页池
    participant P as pCPU2（VM2 已暂停，VTTBR 仍是 VM2）
    S->>T: MAP 到 VM2，池里只剩 1 页
    T->>T: L2 取走最后一页，挂到 L1
    P->>T: 推测走表，缓存“L1 → 这页”
    T->>T: L3 分不到：摘下 L2，还回池
    T-->>S: EBUSY
    Note over T: 修复前：flush 为 false，没有 TLBI
    S->>T: MAP 到 VM3，这页成了 VM3 的表
    S->>P: 恢复 VM2
    P->>T: 沿缓存的项走进 VM3 的表，访问 VM3 的页
    Note over T,P: 修复后：失败的 MAP 也做整个 VMID 的 TLBI，缓存的项在页再分配之前消失
```

SMMU 侧没有这个问题：域跟不上 MAP 时，`block_all` 先断开设备，再整域失效。

**修复**：`s2_map` 失败时一律置 `*flush`。

## 教训

- “VM 不在运行”不等于没有人在走表：直通设备的 SMMU 和暂停 VM 所在的 pCPU 都可能在走。
- 是否要失效，看的是有没有表页离开过这张表，不只是有没有改过叶子。
- 失败路径挂上过的东西，摘下时要按成功路径同样处理。
