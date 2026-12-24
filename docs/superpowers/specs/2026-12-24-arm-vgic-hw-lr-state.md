# ARM vGIC：guest 写寄存器不能让 HW=1 的 LR 进入非法状态

状态：完成（fix `3bc1616f`、test `576a2755`；门禁结果见[报告](../../reports/2026-12-24-arm-vgic-hw-lr-state.md)）。Jira：HV-1（CPU 虚拟化，PMU 直通）。来源：vgic.c `vgic_pmu_pend` 上的 `shortcut:`。

## 问题

PMU 直通给 VM 时，溢出中断 PPI 23 以 HW=1 的 LR 注入。guest 在它 Active 时写 `GICR_ISPENDR0` 的 bit 23，Pending 会被并进同一个 LR，得到 HW=1 且 Pending+Active。

> 更正（RED 调查）：不只是 guest 写寄存器。普通的 PMU 采样在第一次溢出时就会写出这个状态，并且多注入没有溢出的 PMU 中断，见「调查结论与决定」。
GICv3 不允许这种状态，结果由硬件决定。guest 因此能让 hypervisor 写出架构未定义的 LR。

## 先核实（以当前代码和 GIC 规范为准）

1. 上面这条路径今天是否真的可达；QEMU 上能看到什么（LR 内容、guest 的现象、物理 PPI 是否卡在 Active）。
2. 同类路径有没有别的：GICR/GICD 的 ISPENDR、ISACTIVER、ICACTIVER、ICPENDR、IROUTER 写，SGI/LPI 注入，对直通 SPI、PPI 27（vtimer）、PPI 23（PMU）三种 HW=1 中断。
3. GIC 规范对 HW=1 的 LR 状态到底怎么说（IHI 0069，ICH_LR<n>_EL2），以及 KVM、ACRN 之外的参考实现（xvisor、bao）怎么处理。

## 范围与时间盒

1 天。只修 guest 可达的非法 LR 状态，在写 LR 的共同位置修一次，不逐个寄存器打补丁。不可达的路径只记录，不改。

## 调查结论与决定（2026-12-24）

报告：rk3588-gates/lrst/red/scope.md。

**结论：普通的 PMU 采样就会触发，不需要 guest 写寄存器。**
- D 上实测（实时 VM2 加 `--pmu`，`pmu_count sample`）：第一次溢出就写出 `0xf0c0001700000017`，HW=1 且 Pending+Active；324 次溢出列出了 350 个新槽，guest 多收了 PMU 中断。
- 根因：flush 只清 `id >= 32` 的 pending 位，PPI 23 的位一直留到 PMU 复位，之后每次 flush 都再提交一次。
- 读代码另外发现三条 PPI 23 的路径：guest 写 ISPENDR0；guest 先手动 pend 或 activate，溢出并进软件槽，物理 PPI 从此没人停用；HW 槽被更高优先级挤出，放回时丢了物理链接。
- 不可达：PPI 27（vtimer）和直通 SPI，不改。
- 参考：KVM 和 bao 都不写 HW=1 的 Pending+Active；xvisor 与我们改之前相同。GIC 规范原文没取到，不引用原句。

**决定**
1. `vgic_lr_place` 的合并规则改一处：HW 槽 Active 时新的 pend ~~留给调用方等待~~（更正：交给物理中断，见「实现中的一处偏离」）；只有 Pending 时照常合并；软件 Pending 槽遇到 HW 的 pend 换成 HW 槽，软件 Active 槽则等待。
2. flush 选中带物理链接的 PPI 后清掉它的 pending 位；没放下或被挤出时，连同物理链接一起放回。
3. 用如实的说明替换 `vgic_pmu_pend` 上的 `shortcut:`。

**验证的边界**：QEMU 接受非法状态，不报错；能证明修好的是 LR 值和溢出、注入的计数，证明不了真实 GIC 上原来会怎样。

## 实现中的一处偏离（9bf9ded8，并入 3bc1616f）

决定第 1 条原写「HW 槽 Active 时新的 pend 留给调用方等待」。实现改为：flush 把它记到物理 PPI 的 pending，guest 停用后物理中断再次触发，再走正常的注入。
原因：HW 槽的停用不产生退出，留在 flush 里等就没有东西再触发 flush；用 UIE 来触发，则在它是唯一有效 LR 时会立刻反复触发。
代价：这种 pending 在 guest 读 ISPENDR0 时看不到，写 ICPENDR0 也清不掉，代码里有 `ponytail:` 注释。

## 关卡② 审查第 1 轮：PASS with nits

m1（合入前修掉，3bc1616f）：交给物理中断的做法原来只覆盖 PPI。直通 SPI 在 `vgic_lr_clear_vcpu` 注明的竞争下也会被自己的 Active 槽挡住，此时 UIE 一直成立，vCPU 会在维护中断里死循环；改之前同一竞争只是写出非法状态。现在 SPI 和 PPI 同样处理，并且算作已放置。

## 关卡② 增量审查第 2 轮：PASS with nits

- 结论据协调者转述：PASS with nits。
- 最终提交：fix `3bc1616f`，test `576a2755`。
- 门禁（QEMU 和 RK3588）、两张时序图和已知缺口见[报告](../../reports/2026-12-24-arm-vgic-hw-lr-state.md)。门禁全部通过；probe-spi-final 的 rc=2 只是探针多加的 3 次中断让后面的 edu_dma 计数断言失败，探针本身通过。
- 第 1 轮 m1 的死循环在审查前的 0743258f 上用探针复现过：连续 100000 次维护中断触发的 flush，guest PC 不变。
- **已知缺口**：
  - QEMU 静默接受 HW Pending+Active，证明不了真实 GIC 上原来的行为；RK3588 上 develop 在同样负载下也是 600/600，板子没有复现，只说明修复无害；
  - 两种交接只有 QEMU 临时探针的证据，没有硬件证据；
  - 交给物理中断的 pend 在 ISPENDR0 里看不到，ICPENDR0 也清不掉；
  - 直通电平 SPI 在 ICACTIVER 竞争下可能多一次伪中断；
  - 运行期释放直通 SPI 之后，同 INTID 的软件 pend 碰到旧的 Active 副本会丢失；下一个主人不受影响（`gic_spi_config` 在 bind 时清 pending，`gic_v3.c:229`）；
  - `vgic.c` 不在任何 host 构建里；Linux 门禁只检查 PMU 中断到了，不检查数目和溢出数相等；
  - 规范原文没有取到，规则依据 KVM 和 bao 的源码。
