# ARM vGIC：路由给 OFF vCPU 的中断等到它 CPU_ON

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/vgic.c`、`guest/vm.c`、`common/irq/ptdev.c`

## 背景与决定

路由给一个已经 `PSCI_CPU_OFF` 的 vCPU 的 SPI（或 LPI），会进它的 pending 集合，原来在下次 `CPU_ON` 时丢失：

- 直通 SPI 已经被 EL2 ack，物理上一直 Active 到 unbind，设备中断从此送不进来；
- 软件电平线没有 EOI，不会再 resample；
- 真实 GIC 对下电的 PE 会一直保留 pending，等它上电再送。

`ptdev.c` 里的 ponytail 注释记着同类问题：直通线在复位或 create 后立刻触发，落进还没启动的 vCPU 的 pending 集合，第一次 load 就把它丢了。[CPU_OFF 一片](2026-12-11-arm-vgic-cpu-off.md) 的 shortcut（仍路由给自己的 SPI）也是同一个缺口。

决定（2026-12-11）：作为 vGIC 系列第六片补上。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 根因

有两处会丢：

1. `vgic_init` 在每次 load（包括 CPU_ON 后的第一次）都清空 SPI 和 LPI 的 pending 集合。
2. 调试中发现的第二处：vCPU OFF 后，它的 pCPU 的 `cur_vcpu` 仍指向它。CPU_ON 发给目标 pCPU 的 kick 走进 EL2 IRQ handler，`vgic_flush(cv)` 把 pending 集合搬进 live LR，随后 load 把 LR 清空，中断照样丢。只修第 1 处时，用例仍然失败。

## 设计

- `vgic_init` 不再清 pending 集合，LR、VMCR、APR 和 SGI 仍按原样重置。
- SPI pending 集合改在 `vcpu_arch_destroy` 里清（持 `spi_lock`）。VM 复位、销毁和静态 VM 重启都会走这里。LPI pending 集合本来就由 `vgic_vm_lpi_reset`（`vits_vm_init`）在复位时清。
- `vgic_flush` 在 vCPU 状态为 `VCPU_OFF` 或 `VCPU_ON_PENDING` 时直接返回，只顺手清掉 `ICH_HCR_EL2.UIE`（不再欠补位；否则整机 SYSTEM_OFF 时残留的 UIE 会让维护中断在 idle 窗口里反复触发）。load 时状态已是 RUNNABLE，所以 load 里的 flush 照常把等待的中断放进 LR。
- `vm_arch_ptdev_unbind` 在 deactivate 物理 SPI 之后，把还在各 vCPU 集合里等待的副本清掉：它属于刚结束的绑定。集合现在会保留到下一个 guest 的第一次 load，不清就会多送一次。
- `vgic_cpu_off` 对仍路由给自己的 SPI 只把 pending 位写回自己的集合，不走 `vgic_inject_spi`：那会在本地 flush 时把它放回马上要清空的 LR。
  2026-12-26 补：这样还不够。完成的电平线仍高时会立刻再注入给这个还在 RUNNING 的 vCPU，本地 flush 把它和刚写回的 SPI 一起放进 LR，CPU_ON 时被清掉。现在从 `vgic_cpu_off` 到下一次 load，`lr_off` 挡住 flush（[vGIC 随机测试](2026-12-26-vgic-fuzz.md)的 F1a）。同样的状态判断原来只在 flush 里，`vgic_lr_clear_asked` 会改写 SYSTEM_OFF 留下的旧列表，现在也直接返回（F1c）。
- `ptdev.c` 的 ponytail 注释改成说明：第一次 load 会保留这个 pending。

设计模式：沿用已有的 pending 集合和状态机，不新增结构。

## 验证

- QEMU `psci` 用例：vCPU1 CPU_OFF 之后，vCPU0 把 SPI 41 路由给 vCPU1 并用 `ISPENDR` 置 pending，然后 CPU_ON vCPU1。vCPU1 重新上线、打开中断接口后，必须收到这个 SPI；vCPU0 检查一共收到两次（第一次是 CPU_OFF 转交那次）。修复后 ALL PASS。
- 变异：
  - 换回原来的 `vgic.c`：FAIL；
  - 只去掉 `vgic_flush` 的状态判断：FAIL；
  - 只恢复 load 时清 SPI 集合：FAIL。
  两处修改缺一不可，用例都能抓住。
- 同一用例还覆盖仍路由给自己的 SPI：vCPU1 在关中断的状态下把 SPI 42 路由给自己并置 pending（此时在自己的 LR 里），然后 CPU_OFF。要求 re-ON 后由 vCPU1 收到。handler 记录收中断的 Aff0，两次检查都确认是哪个 vCPU 收到的。变异：把 `vgic_cpu_off` 里 `t == v` 的分支改回 `vgic_inject_spi`，FAIL。

## 不做

- 发给 OFF vCPU 的 SGI 照旧在 CPU_ON 时丢弃（`sgi_pending` 在 load 时清），与原有设计一致。
  2026-12-26 补：load 时的清除原来不拿 `sgi_lock`，并发的发送者可以把 CPU_OFF 之前的 SGI 写回，投给新上下文；现在经 `vgic_sgi_clear_pending` 在锁里清。见[host 真并发测试](2026-12-26-host-race-test.md)的 T1。
- 软件线（例如 `vuart_reset` 之前 vUART 的一次脉冲）在 `vcpu_arch_destroy` 清集合之后、新 guest 第一次 load 之前置的 pending，会留到新 guest，最多多送一次。直通线的副本由 unbind 清掉。
