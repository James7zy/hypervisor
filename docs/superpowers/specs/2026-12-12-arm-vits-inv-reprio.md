# ARM vITS：INV/INVALL 之后刷新已列入 LR 的 LPI 优先级

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`

## 背景与决定

[优先级刷新一片](2026-12-12-arm-vgic-reprio.md) 让 `vgic_flush` 刷新只 pending 槽的优先级，并在 `IPRIORITYR` 写之后 flush 相关 vCPU。
LPI 的优先级来自 guest 内存里的配置表，经 ITS `INV`/`INVALL` 重新载入（`cfg_load`）。命令处理完只调 `vgic_vm_refill`，
它只 flush pending 集合里有东西的 vCPU。只把这个 LPI 列在 LR 里的 vCPU 不 flush，那份副本保留旧优先级；PMR 屏蔽旧优先级时，
它要等到屏蔽打开才进来。该 spec 的「不做」记下了这一点。

决定（2026-12-12）：作为 vGIC 系列下一片补上，时间盒 0.5 天。

## 设计

- 把 `vgic_post_run` 里按掩码 flush 非 OFF vCPU 的循环提成 `vgic_vm_reprio(m, mask)`（`vgic_v3_mmio.c`），`IPRIORITYR` 写和 vITS 共用。
- `vits_mmio` 在命令处理后，原来 `refill` 时调 `vgic_vm_refill`，现在调 `vgic_vm_reprio(m, 全部 vCPU)`。全部 vCPU 的 flush 包含了
  原来只 flush 有 pending 的那些。`MOVI` 也置 `refill`，同样改为 flush 全部非 OFF 的 vCPU；多出的 flush 对没有 pending 也没有列入的
  vCPU 不做事，只多一次 kick（Linux 屏蔽/解除屏蔽 LPI 发 `INV`，改亲和性发 `MOVI`，频率未测；若在 profile 里出现，`MOVI` 可退回 `vgic_vm_refill`，它不改优先级）。
- `EnableLPIs` 那条路径（`vits_lpis_enabled`）仍调 `vgic_vm_refill`。它对整个 VM 重新载入配置，而 EnableLPIs 按重分发器打开：别的 vCPU 可能已列入 LPI，guest 在内存里改了它的优先级却没发 `INV`。架构允许这种不经 `INV` 的改动一直被缓存，所以这里不刷新 LR 里的副本。

设计模式：复用 `vgic_post_flush` 和已有的锁外 flush 入口，只把重复的循环提成一个函数，不新增结构。

## 验证

- host `vits_test`：桩掉 `vgic_vm_reprio`，检查 `INV` 和 `INVALL` 各调用一次，掩码是全部 vCPU；`EnableLPIs` 只调 `vgic_vm_refill`。
- 变异：只换回 `hypervisor/`，这两条断言 FAIL。
- `vgic_flush` 刷新优先级这一半已有 QEMU 用例（优先级刷新一片的 SGI 9）。

## 不做

- 没有 LPI 的 QEMU 端到端用例：现有 SVM 用例都不驱动 vITS，要从裸机搭 Device/Collection 表、ITT、配置表和 pending 表，
  再由 VM0 经 `HC_VM_INJECT_MSI` 注入。等有 SVM 侧的 vITS 驱动时再补。
  已由 [vITS 端到端用例](2026-12-12-arm-vits-lpi-e2e.md) 补上（中断改由 VM1 直通的 edu 自己发 MSI）。
- Linux 运行时只经 `INV` 改 LPI 的使能位，不改优先级；本片主要面向自写驱动的 guest。
