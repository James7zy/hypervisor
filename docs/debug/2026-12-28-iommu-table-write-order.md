# IOMMU：父表项先于新表页到内存

[spec](../superpowers/specs/2026-12-28-iommu-table-order.md)。修复：3a5cc69c（VT-d）、1ad3e9c3（AMD-Vi）；测试：713e0267。

两处都是读代码发现、在 host 缓存模型上复现的，**没有在真机上见过**。

## 怎样发现的

[拆块 spec](../superpowers/specs/2026-12-28-stage2-live-split.md) 核对“设备在用时谁会改表”，读到 `vtd.c`：先在缓存里改完所有表，最后按地址升序 `clflush` 整个页池。不 snoop 的单元（`ECAP.C` = 0）看到的是内存，不是缓存，那么父表项和新表页谁先到内存？没有东西保证。

## VT-d 的缺陷

```mermaid
sequenceDiagram
    participant S as Service VM
    participant C as vtd.c / npt.c（缓存）
    participant M as 内存
    participant U as VT-d 单元（ECAP.C = 0）
    Note over M: 页 P 曾是 VM2 的叶子表，内存里还是旧叶子
    S->>C: 暂停 VM3（设备不停），MEM_REGION MAP
    C->>C: 取页 P，在缓存里清零
    alt 修复前
        C->>C: 父表项指向 P
        C->>M: 父表项先到：行被换出，或刷池先刷到它
        U->>M: 走表：父表项 → P → VM2 的旧叶子
        Note over U: VM3 的设备能 DMA 到 VM2 原来的页
        C->>M: P 的清零才到
    else 修复后
        C->>M: publish：clflush P，mfence
        C->>C: 父表项指向 P
        C->>M: 父表项何时到都可以
        U->>M: 走表：旧的父表项，或新父表项 → 清零后的 P
    end
    C->>U: inval_all，等完成
```

- 旧页若曾是上层表，它的表项会被当成可写的 4 KB 叶子，指向 IOMMU 自己的表页（模型）。由此改表、到达任意内存是推断。
- 触发：带直通设备的 DM VM 暂停后，Service VM 对它发 `HC_VM_MEM_REGION`。仓库里没有程序这样做。

**只调整刷的次序不行。** 脏缓存行随时可能被换出，先写父表项就已经晚了。必须先把新表页刷到内存，再写父表项。`npt_fmt` 因此多了 `publish`，`child()` 和 `split_at()` 在挂表之前调用。

## AMD-Vi 的缺陷

页表没有问题（`DTE.SD` = 0，走表 snoop）。问题在设备表：`Control.Coherent`（位 10，复位值 1）决定读 DTE 是否 snoop，`x86_iommu_init` 写整个寄存器时把它清掉了，而驱动从不刷设备表。IOMMU 可能读到启动时的 0（V = 0，不翻译），或已释放设备的旧 DTE。修复是两次写寄存器时都带上这一位。

## 为什么以前的门禁看不到

QEMU 的 IOMMU 直接读 guest 内存，没有缓存这一层，所以 QEMU 门禁对这类缺陷永远是绿的。`iommu_order_test` 改用模型：每个字记录“内存里可能是什么”的全部取值，每次写和每次 `clflush` 之后按所有取值走一遍表。

写这个模型时踩到的几处：

- **只查“走不到别人的页”不够。** 去掉拆块的 publish，旧内容恰好是 0，检查照样通过。还要查“没撤掉的邻页始终走得到”。
- **新表页必须真的被别的 VM 用过。** 否则内存里本来就是 0。测试断言复用到了旧页。
- **初始内存不能是 0。** `.bss` 是在缓存里清零的，内存里是装载器留下的东西。
- **漏掉插桩会变成假通过。** 测试在每个 hook 返回后核对：每个字的当前值都在模型里，否则失败。

## 教训

- 走表的一方不 snoop 时，“先填子表，再挂父表项”说的是**到内存**的次序，不是写指令的次序。
- 整个写一个控制寄存器之前，先看它的复位值里有没有该保留的 1。
