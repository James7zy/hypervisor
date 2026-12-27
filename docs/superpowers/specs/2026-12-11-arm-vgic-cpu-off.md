# ARM vGIC：CPU_OFF 时转交留在 LR 里的 SPI

日期：2026-12-11 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vgic/`、`vmexit/vpsci.c`

## 背景与决定

guest 改 `GICD_IROUTER` 时，已经进了旧 vCPU LR 的 SPI 留在原地完成。旧 vCPU 若随后 `PSCI_CPU_OFF`，下次 `CPU_ON` 时 `vgic_init` 会清空它的 LR，这个 SPI 就丢了：
- 电平线没有 EOI，会一直保持；
- 直通 SPI 在物理上一直 Active，直到 unbind。

`vgic_post_run` 里原来有一条 ponytail 注释记着这个问题，触发条件是“guest CPU hotplug”。Linux 下线一个 CPU 的顺序是：关中断，把它的中断迁走（写 IROUTER），然后 CPU_OFF。这时它 LR 里还没被取走的 SPI 正好落进这个缺口，所以 `make test-linux` 之外，只要有人在 guest 里做 CPU hotplug，就会踩到。

决定（2026-12-11）：作为同日 vGIC 系列的第四片补上（前三片：DIR、RPR/CTLR、ISPENDR）。这是一次范围扩大，记在这里。时间盒 0.5 天。

## 设计

`psci_cpu_off_self` 在把 vCPU 置为 OFF 之前调 `vgic_cpu_off()`。它在这个 vCPU 自己的 pCPU 上处理 live LR1..LR3：

1. 纯函数 `vgic_lr_cpu_off`（放在 `vgic_lr_place.c`，host 可测）逐槽分类：
   - SPI（32..1019）还带 pending：记入 `pend[]`；
   - HW 槽且 Active：pINTID 记入 `hwact[]`；
   - SW 槽且 Active：State 置 0，保留 EOI 位，交给 `vgic_lr_completed` 作为一次 resample 完成；
   - 其余（含 SGI、LPI）清 0。
2. `vgic_lr_completed` 取出要 resample 的电平线；LR1..LR3（live 和影子）全部清 0，`ICH_HCR_EL2.UIE` 也清掉（不再欠补位）。
   2026-12-26 补：~~“其余清 0”包括 guest 已 EOI、维护中断还没取到的槽~~，那条电平线就再不 resample 了；现在这种槽留给 `vgic_lr_completed`（[vGIC 随机测试](2026-12-26-vgic-fuzz.md)的 F1b）。
3. `hwact[]` 用 `gic_spi_clear_active` 在分发器上 deactivate（与 unbind 时的做法相同，任何 PE 都能做）。
4. `pend[]` 用 `vgic_inject_spi` 投给 `vgicd_spi_target` 算出的当前路由目标。直通 SPI 的物理侧仍是 Active，目标 flush 时照常以 HW 链接注入。
5. 最后对完成的电平线调 `virq_eoi`：线还高就重新 raise，结果与 pending 合并。

设计模式：复用已有的纯函数模块和 `vgic_lr_completed` / `virq_eoi` 的完成路径，不新增结构。

## 验证

- host：`vgic_lr_place_test` 覆盖：
  - pending 的 HW 槽和 SW 槽转交；
  - Active+Pending 的 SW 电平线既转交又报告完成；
  - Active 的 HW 槽交出 pINTID；
  - 只有 pending 的 SW 槽不报告完成（resample 位留给目标）；
  - SGI、LPI 丢弃。
- QEMU：`psci` 用例：
  1. vCPU1 关中断，把 SPI 41 路由给自己并用 `ISPENDR` 置 pending，此时它在 vCPU1 的 LR 里；
  2. 再把它路由给 vCPU0，然后 CPU_OFF；
  3. 要求 vCPU0 收到它，且只收到一次。
- 变异：去掉 `vgic_cpu_off()` 调用后，这一项 FAIL（CHECK FAILED）。

## 不做

- 仍然路由给这个 vCPU 自己的 SPI：本地 flush 会把它放回这个 vCPU 自己的 LR，下次 CPU_ON 时被 `vgic_init` 清掉；如果是直通 SPI，物理上会一直 Active 到 unbind。这和本片之前一样，而 Linux 会先改路由，代码里有 `shortcut:` 注释。真实 GIC 会把它留在分发器上，等有 guest 在中断仍路由给自己时就下线 CPU，再做。（已由 [OFF vCPU 的 pending 一片](2026-12-11-arm-vgic-off-pending.md) 补上。）
- LR 里的 SGI 和 LPI 直接丢弃。LPI 要按 ITS collection 重新找目标，本片不做。LPI 已由 [CPU_OFF 保留 LPI](2026-12-12-arm-vgic-cpu-off-lpi.md) 补上（留在本 vCPU 的 pending 表，与硬件一致）。
- LR0（vtimer PPI 和 vCPU 自己的 PPI）不处理：它们属于这个 vCPU，CPU_ON 时本来就重置。
- 直通 SPI 在旧 pCPU 上被 ack，转交后由目标 pCPU 经 HW 链接 deactivate。这种跨 PE 的 deactivate 在 GIC-600（RK3588）上没有验证（改路由的已有路径也依赖同一假设）。用 `GICD_ICACTIVER` 从任意 PE deactivate 在架构上是允许的。
