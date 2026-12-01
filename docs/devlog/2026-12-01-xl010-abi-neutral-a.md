# XL-010 片 A：中性 hypercall ABI

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-xl010-abi-neutral-a.md)，决策见 ADR-0034。

## 做了什么

- 通用层只认调用号 `HC_NR(module, index)`；arm64 的 HVC 线上值仍是 `0x87000000 | 调用号`，陷入时剥掉。
- 中断：`HC_VM_IRQLINE(vmid, virq, op)`，op = 0 拉低 / 1 拉高 / 2 脉冲；`HC_VM_INJECT_IRQ` 退役（ENOSYS，
  号码不复用）；`HC_VM_INJECT_MSI` 只占号。
- 物理中断所有权表 `irq_owner`；查询调用 `HC_IRQ_OWNER_QUERY`（号码不变）。
- HSM：调用号从 uapi 移到内核内部头 `hsm_hc.h`；ioctl `SET_IRQLINE {vmid, virq, op}`、`IRQ_OWNER {irq, …}`。
- 版本 0.5；`check-arch-boundary.sh` 不再有临时豁免，`SMCCC` 也算 GIC/ARM 词汇。

## 怎么用

```c
/* Service VM 内（HSM 之外的裸调用，arm64）：给 VM1 的 45 号线一个脉冲 */
hvc(0x87000402, /*vmid*/ 1, /*virq*/ 45, /*op*/ 2);
```

DM 经 HSM：`ioctl(fd, HV_HSM_IOCTL_SET_IRQLINE, &(struct hv_hsm_irqline){1, 45, HV_HSM_IRQLINE_PULSE})`。

## 怎么排查

- `HC_ENOSYS`：用了退役的 `0x0400` 或保留的 MSI 号；或者号码不在 `0x8700xxxx` 段（会得到
  `SMCCC_NOT_SUPPORTED` 并在 EL2 打印 unknown func_id）。
- `HC_EINVAL`：线不可路由（arm64 只有 32..1019）、被别的来源占用（例如 vuart 的 33）、op 不对线的触发方式
  （边沿线上 HIGH/LOW，电平线上 PULSE）。线的触发方式由第一次使用决定，之后不变。
- 电平线拉高后只来一次：arm64 还没有 EOI 重采样（H-243），先拉低再拉高。

## 为什么这样做

- 号码与陷入指令解耦是 ACRN 的做法：x86 上 `VMCALL`/`VMMCALL` 把号码放 RAX，通用分发表一份。
- 退役加新号而不是原地改义：旧 HSM 得到明确的 ENOSYS，而不是把“SPI 号”当成“virq + op”误解。
- 线的触发方式由首次使用认领：DM 与直通不会同时驱动一条线，也不需要额外的“声明”调用。
