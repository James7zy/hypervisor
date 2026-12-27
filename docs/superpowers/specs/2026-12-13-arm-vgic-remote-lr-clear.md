# ARM vGIC：清除别的 pCPU 上正在运行的 vCPU 的 LR

日期：2026-12-13 · 架构：ARM64 · 范围：`vgic.c`、`vgic_v3_mmio.c`、`irq_handler.c`、`arch/vm.h`

- 来源：[LR 清除一片](2026-12-11-arm-vgic-lr-clear.md)「不做」里的「其它 pCPU 上正在运行的 vCPU 的 LR 不动（`shortcut:`）」
- 风险：R3（vGIC 跨 pCPU 状态；新增 kick 处理里的一步）
- 时间盒：1 天
- 状态：已完成

## 背景与决定

guest 写 `GICD_ICPENDR`/`ICACTIVER`（或别的 vCPU 帧上的 `GICR_ICPENDR0`/`ICACTIVER0`）时，`vgic_lr_clear_vcpu` 要清掉已经列在目标 vCPU LR 里的副本。原来分三种情况：
- 目标是当前 vCPU：改 live LR；
- 目标不是任何 pCPU 的当前 vCPU：对保存的 LR 做 compare-and-swap；
  2026-12-26 补：这条路径会丢清除（先读 `cur_vcpu`，再 CAS 一份换入方已经读过的保存 LR），已删除。现在除调用者自己的当前 vCPU 外一律记 `lr_clr`，换出的 vCPU 在下一次 `vgic_restore` 执行；一个 vCPU 的列表只由它自己的 pCPU 写。见[host 真并发测试](2026-12-26-host-race-test.md)的 T2。
- 目标是另一个 pCPU 的当前 vCPU：直接忽略。

忽略的结果是 guest 看得到的偏差：中断已经被清掉，仍然会送达；Active 也清不掉。用例可以稳定复现：vCPU1 独占 pCPU1，屏蔽中断自旋时不会退出。

决定（2026-12-13）：把这个 shortcut 换成真正的实现。

## 设计

live LR 只能由它所在的 pCPU 写，所以发起方只记请求，由那个 pCPU 执行：

1. 每个 vCPU 增加 `lr_clr[2][32]`：第 0 张记 ICPENDR，第 1 张记 ICACTIVER，第 w 字第 n 位对应 INTID 32w+n。
2. `vgic_lr_clear_vcpu` 碰到第三种情况时，用原子或把 mask 记进目标的 `lr_clr`，并置 `*asked`。`lr_clear` 把它汇总进 `post->asked`。`vgic_post_run` 在锁外对这些 vCPU 调 `vgic_post_flush`：它们在别的 pCPU 上，所以效果就是 kick。
3. 新函数 `vgic_lr_clear_asked(v)` 在 v 自己的 pCPU 上、v 是当前 vCPU 时执行：逐字原子取走请求，持 `vgic_lock` 调 `vgic_lr_clear_vcpu`（此时走 live 路径），在锁外对完成的电平线 `virq_eoi`。它有两个调用点：
   - kick 处理里 `vgic_flush(cv)` 之前；
   - `vgic_restore` 里写完 LR、`vgic_flush` 之前。sched 先置 `cur_vcpu` 再 resume，发起方在这之间看到的请求就由 restore 执行。
4. `vgic_init` 清空 `lr_clr`，免得旧请求落到 CPU_ON 之后的新 LR 上。

一个 HW 槽在 live 路径里照旧 `gic_spi_clear_active`，电平线照旧报告重采样，和本地清除一样。live 路径改过的槽同时写回保存的 LR（和 `vgic_flush` 一样）：kick 可能落在一个 BLOCKED 或被暂停、已经保存过的当前 vCPU 上，之后 pCPU 换进别的 vCPU 时不会再保存它，只改 live 的话清除会丢，HW 槽的物理 SPI 却已经 deactivate（审查 M1）。

kick 处理在可能直接 `hv_restore` 的 pause 分支之前就执行请求；`vgic_lr_clear_asked` 先不加锁地扫一遍，只有碰到非零字才取 `vgic_lock`，平时每次 kick 和 restore 只多 64 次普通读。

`lr_clr` 让 `struct vcpu` 长了 256 字节，`tests/check_offsets_target.c` 里钉住的 `state`/`launched` 偏移随之更新（这两项不被汇编读，钉住只为让插入字段时被注意到）。

设计模式：Command（请求位图）+ 由所有者 pCPU 执行。沿用已有的「发起方记 pending、kick 所有者、由所有者写 live LR」模式（SGI、SPI 注入都是这样），不新增 IPI 类型。

## 验证

- `psci` 用例新增两步（vCPU1 在 pCPU1 上运行、屏蔽中断、不退出）：
  - SPI 44 列入 vCPU1 的 live LR 后，vCPU0 写 `GICD_ICPENDR1`。vCPU1 解除屏蔽后不应收到它。
  - vCPU1 手动 IAR 拿下 SPI 46（Active 在它的 live LR 里），vCPU0 写 `GICD_ICACTIVER1`。vCPU1 读自己的 `ISACTIVER1` 应变为 0。
  - vCPU1 的轮询每次都会陷入，所以按时间限定在 50 ms。
- vCPU1 用 `ICC_HPPIR1_EL1`（只看 LR，不陷入）确认 SPI 44 已列入，再屏蔽着等 1 ms 给 vCPU0 的 kick 留时间，然后才解除屏蔽。
- develop 上两行都 FAIL（TDD 的红）。
- 变异 (1)：kick 处理不调 `vgic_lr_clear_asked`：两行 FAIL。
- 变异 (2)：post 阶段不 kick：两行 FAIL。
- `make host-test` 通过（`vgic_mmio_test` 的 stub 随机报告 asked，覆盖 post 阶段这条分支）；六项门禁（host-test、test、test-linux、test-x86 svm/vmx、rk3588 build）在 1c6de734 全部 rc=0；第一轮在 f924de6d 上 `make test` 因钉住的 `vcpu.state` 偏移失败，已更新。之后只加了「已确认列入」这一条检查，`test-qemu-psci` 重跑通过。

## 不做

- `vgic_restore` 这个调用点没有确定性的用例：要让发起方恰好在目标 pCPU 置 `cur_vcpu` 与 resume 之间写入，时序打不准。它和 kick 处理共用同一个函数。
- 「kick 落在已保存的 BLOCKED 当前 vCPU 上、之后 pCPU 换走」（M1）也没有用例：要同一 VM 的另一个 vCPU 在别的 pCPU 上发起，同时目标 pCPU 上还有别的 VM 的 vCPU 排队，现有 profile 里没有这种组合。写回保存的 LR 这一行由代码审查保证。
- 读回（`ISPENDR`/`ISACTIVER` 读别的 pCPU 上正在运行的 vCPU）仍读保存的 LR，可能晚一次退出（[live state 一片](2026-12-11-arm-vgic-live-state.md) 的 `shortcut:`）：读要同步等对方回答，是另一件事。
- `ISACTIVER` 写别的 vCPU 仍忽略（[set writes 一片](2026-12-11-arm-vgic-set-writes.md) 的 `shortcut:`）。
- 写入后到对方 pCPU 收到 kick 之间，guest 仍可能看到这个中断，和真实 GIC 上写入要过一会儿才生效一样。
  2026-12-26 补：这一段里还有两处偏差。一是 kick 之前目标的 flush 把副本移出了 LR（挤出、撤回、CPU_OFF 转交），kick 找不到它，清掉的中断仍会送达；二是清除之后的新 pend 合并进旧副本，kick 把它也清掉。现在副本离开 LR 时带走清除，pend 之前先撤回清除，见 [vGIC 随机测试](2026-12-26-vgic-fuzz.md)的 F3。
- RK3588 未跑。
