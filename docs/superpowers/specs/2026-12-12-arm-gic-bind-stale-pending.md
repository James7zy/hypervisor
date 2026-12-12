# GIC：直通 SPI 绑定时清掉上一任留下的物理 pending

日期：2026-12-12 · 架构：ARM64 · 范围：`gic_v3.c`（`gic_spi_config`）、irqinj 用例

## 背景与决定

[ISPENDR 一片](2026-12-11-arm-vgic-ispendr.md)的「不做」记着：直通 SPI 被 release 时，物理分发器上可能留着 pending，
例如设备在解绑前刚触发一次边沿，或者 guest 的 `ISPENDR` 在锁外读到 `pt_phys` 后、置物理 pending 前，这条线被释放了。
`vm_arch_ptdev_unbind` 只 disable、清 active、清 vCPU 集合，不清物理 pending；下一个绑定者使能这条线时，会多收一次
不属于它的中断。下一个绑定者可能是另一个 VM，所以这是跨 VM 的影响。

决定（2026-12-12）：按那条记录的做法，在 `gic_spi_config`（唯一调用方是 `vm_arch_ptdev_bind`）里清物理 pending，
放在改写触发方式之后、使能之前，按新绑定的触发方式清。在绑定时清，而不是在解绑时清：解绑之后、下次绑定之前才置上的
pending（上面那个竞争的绝大多数情形）也一并清掉。电平线若设备仍在拉高，`ICPENDR` 只清锁存，它仍是 pending，使能后照常送达。

`vm_arch_ptdev_bind` 还由 `ptdev_reset_vm` 调用（VM 复位、`vm_set_affinity`）：同一个 VM 重新绑定时，锁存的边沿同样被丢掉。
这是有意的：复位时那个边沿属于上一次运行的 guest；`vm_set_affinity` 只作用于尚未启动的 VM。进展记在 epic HV-3。时间盒半天。

## 设计

- `gic_spi_config`：`gic_spi_disable` → 改组、优先级、触发方式、路由 → `gic_spi_clear_pending` → 使能。
- 设计模式：不新增结构。

## 验证

- irqinj 用例：原有一步是 release 之后 VM0 经测试钩子在物理分发器上置 SPI 100 pending（关着的线，不应送达）。新增一步：
  再把它分给 VM1 的线 45，300 ms 后打 `pt reassigned`；然后置一次新的 pending，VM1 收到第 6 次投递；再 release，之后不能
  有第 7 次。运行脚本要求第 6 次投递出现在 `pt reassigned` 之后（残留 pending 会在那 300 ms 里送达）。
- `make test-qemu-irqinj` 通过；去掉清 pending 那一行 → `IRQINJ FAIL: a stale pending reached the next binding`。

## 补充：重新绑定改为边沿触发（2026-12-12）

上面那一步原来仍按电平绑定，边沿配置的直通 SPI 一直没有用例（[ISPENDR 一片](2026-12-11-arm-vgic-ispendr.md)「不做」）。
现在 irqinj 的第二次绑定改用边沿（`HC_PTDEV_ASSIGN` 的 x4 = 0），一步覆盖两件事：同一条物理线从电平改成边沿，残留 pending
仍被清掉；边沿的直通 SPI 照常经 HW 链接送达一次、deactivate 后物理侧不再 Active。

- 测试钩子 op 3 的返回值多一位：bit 2 是物理 `GICD_ICFGR` 的边沿位。重新绑定后要求读回「使能、边沿、路由到 pCPU 2」，
  投递之后要求物理侧不再 Active。
- `make test-qemu-irqinj` PASS；变异（`gic_spi_config` 不管传入什么都配成电平）→ `IRQINJ VM0 FAIL pt edge config`。
- QEMU 分不出清 pending 放在改写 ICFGR 之前还是之后：它对电平线的 `ICPENDR` 只清锁存，没被拉高的线两种顺序结果相同。
  顺序依据的是架构（见上面「决定」），不是测试。

## 不做

- 清 pending 与使能之间设备真正触发的边沿照常保留；清之前、绑定配置期间到来的边沿会被丢掉（此时线已 disable，
  原本也不属于任何已使能的绑定）。
- 残留窗口：`vgic_post_run` 在锁外读 `pt_phys`。若它在读到旧绑定后停住，跨过整个 release 和下一次绑定的清除，之后才置物理
  pending，新绑定者（可能是另一个 VM）仍会多收一次。窗口从「直到下次绑定」缩到「跨过下次绑定的清除」，没有完全关上。
  触发条件：出现跨 VM 的直通线复用且观察到多余中断。届时在 `ptdev_lock` 下、确认 `ptdev_bound(m, phys)` 后再置物理 pending。
- RK3588 上未验证（GIC-600 的 `GICD_ICPENDR` 行为同架构，未实测）。
