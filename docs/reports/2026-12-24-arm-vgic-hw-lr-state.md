# arm64 vGIC：硬件中断不再列成 Pending+Active，一次 PMU 溢出只注入一次

> 日期：2026-12-24。关联：HV-1（CPU 虚拟化，PMU 直通）。设计与调查见 [spec](../superpowers/specs/2026-12-24-arm-vgic-hw-lr-state.md)，
> RED 调查报告在 `hv-artifacts/rk3588-gates/lrst/red/scope.md`。
> 改动只在 hypervisor 的 vGIC（`vgic.c`、`vgic_lr_place.c`、`vgic_lr.h`），DM、hsm.ko 和镜像都不变。

## 用户看到了什么

在 QEMU 上，PMU 直通的 VM 里用 perf 采样，guest 收到的 PMU 中断比真正的溢出多：

- D 上的 QEMU，实时 VM2 加 `--pmu`，跑 `pmu_count sample`，用 EL2 里的临时探针计数（`red/probe-pmu-sample.log`）：
  - 在 QEMU 里，EL2 收到 **324 次**溢出，hypervisor 却列出了 **350 个** PMU 的新 LR 槽；guest 的 `arm-pmu` 计数是 331。
  - 多出来的是没有溢出的“幽灵” PMU 中断：perf 把它们当成采样，结果不准。
- **第一次溢出**时，hypervisor 就往 LR1 写了 `0xf0c0001700000017`：State=0b11（Pending+Active），HW=1，Group 1，
  优先级 0xc0，pINTID 23，vINTID 23。
  - 一个链接到物理中断（HW=1）的 LR 不能同时是 Pending 和 Active：pending 状态由物理中断保存。KVM 的原话是
    “Never set pending+active on a HW interrupt, as the pending state is kept at the physical distributor level”
    （`arch/arm64/kvm/vgic/vgic-v3.c:130`）。
  - QEMU 静默接受这个状态，guest 看不出异常；真实 GIC 上会怎样，结果由硬件决定。
- 这不需要 guest 做任何特别的事，普通的 Linux perf 采样就会触发。原来代码里的 `shortcut:` 认为只有 guest 手动写
  GICR_ISPENDR0 才会到这一步，这个判断落后于实际情况。

## 根因

- PMU 溢出（PPI 23）进来时，EL2 只做 priority drop，把它挂在 vCPU 的 pending 集合里（`vgic_pmu_pend`），
  `vgic_flush` 再把它列成 HW=1、pINTID 23 的 LR。
- flush 选中一项之后会把它从 pending 集合里清掉，但只对 `id >= 32` 的 SPI 这么做。PPI 23 的位一直留着，直到 PMU 复位。
- 于是之后每一次 flush 都再提交一次这个溢出：
  - 遇到 guest 正在处理的、Active 的 HW 槽，`vgic_lr_place` 按 vINTID 把 Pending 合并进去，得到 **HW Pending+Active**；
  - 遇到空槽，就列出一个新的 HW Pending，guest 收到一次**幽灵中断**。

读代码还找到了另外三条 PPI 23 的路径，都由 host 测试覆盖：

1. guest 在 HW 槽 Active 时写 GICR_ISPENDR0 bit 23（原来 `shortcut:` 说的那条），同样合并成 Pending+Active；
2. guest 先手动 pend 或 activate 23，得到一个软件槽，之后真正的溢出也合并进这个软件槽，物理链接丢了，物理 PPI 从此没人停用，
   这个 pCPU 上的 PMU 中断全部丢失；
3. HW Pending 槽被更高优先级挤出时，只记下了 vINTID，23 被放回 SGI 队列变成软件中断，物理 PPI 同样一直 Active。

vtimer（PPI 27，只在 LR0）和直通 SPI 走不到前两种情况。直通 SPI 只在下面「交给物理中断」一节说的竞争里会碰到 Active 的 HW 槽。

## 改了什么

| commit | 内容 |
|---|---|
| `3bc1616f` | hypervisor 3 个文件，+101/-26：<br>- `vgic.c` 的 flush：选中带物理链接的 PPI 时也清掉 pending 位；没放下或被挤出时，连同物理链接一起放回 pending 集合，不再放进 SGI 队列；Active 的 HW 槽挡回来的 pend 交给物理中断；<br>- `vgic_lr_place.c`：合并规则（下一节），被挤出的 HW 项带着 pINTID 交回；新增 `vgic_lr_hw_held`；<br>- `vgic_lr.h`：声明与注释。<br>`vgic_pmu_pend` 上的 `shortcut:` 换成如实的说明，加一条 `ponytail:`。 |
| `576a2755` | 测试：`tests/host/vgic_lr_place_test.c`，+154/-5。 |

### 合并规则（`vgic_lr_place`，写 LR 的共同位置）

一个 vINTID 永远只占一个 LR，所以新来的 pend 仍按 vINTID 找已有的槽：

| 已有的槽 | 新的 pend | 结果 |
|---|---|---|
| HW，只有 Pending（guest 还没取走） | 任何 | 照常合并 |
| HW，Active | 任何 | **不放**，槽不变，交给调用方（见下一节） |
| 软件，任何状态 | 软件 | 照旧 OR Pending |
| 软件，只有 Pending | HW（PMU 溢出遇到 guest 手动 pend 的 23） | 换成 HW 槽，物理链接接管这个槽 |
| 软件，Active | HW | 不放，等这个软件槽 EOI 之后再列 |

所以 HW=1 的 LR 不会再被写成 Pending+Active。

### 交给物理中断，而不是在 flush 里等

被 Active 的 HW 槽挡回来的 pend，flush 把它记到这个槽的**物理 INTID** 上（PPI 用 `gic_ppi_set_pending`，SPI 用
`gic_spi_set_pending`），和 GICD_ISPENDR 对直通 SPI、`vgic_vtimer_set_pending` 对 vtimer 的做法一样。物理 INTID 在 guest
停用这个槽之前一直是 Active（EL2 只做 priority drop），所以它会在 guest 停用之后再次触发，走正常的注入，不会提前。

为什么不能把它留在 flush 里等：

- HW 槽的停用不产生任何退出，留着等就没有东西会再触发一次 flush；
- 改用 underflow 维护中断（`ICH_HCR_EL2.UIE`）来触发也不行：这个 Active 的 HW 槽是唯一有效的 LR 时，UIE 条件一直成立，
  维护中断会立刻反复触发。

能走到这里的情况：

- PMU 的 PPI：guest 在 HW 槽 Active 时自己写 GICR_ISPENDR0；
- 直通 SPI：另一个 vCPU 的 ICACTIVER 和目标 vCPU 的切入竞争（`vgic_lr_clear_vcpu` 注释里说的那种），SPI 在旧副本还列着 Active
  时再次触发。

第 1 轮审查（m1）指出，这个交接最初只覆盖了 PPI。直通 SPI 在上面的竞争下也会被自己的 Active 槽挡住，这时 UIE 一直成立，
vCPU 会在维护中断里死循环；修改之前同一个竞争只是写出非法状态。合入版本对 SPI 和 PPI 同样处理，并把它们算作已放置。

- **m1 的证据**（`gate/old-0743258f/probe-spi-2-transcript.log`，审查前的 0743258f 加临时探针）：把 SPI 37（edu 的 INTx）在它的 HW 槽 Active 时再作为 HW want pend 一次，连续 100000 次维护中断触发的 flush（`maint +99999`），guest 的 PC 一直停在 `0xffff8000800100b4`；直到第 164558 次 flush 槽才离开 Active。这个探针本来就是为了复现死循环，rc=2 是预期结果。同一版本上 PMU 的交接已经正常（held 40，Pending+Active 0）。

```mermaid
sequenceDiagram
    participant PMU as 物理 PPI 23
    participant E as el2_irq_handler
    participant F as vgic_flush
    participant LR as ICH_LR（HW=1）
    participant G as guest
    PMU->>E: 溢出
    E->>E: priority drop，物理 PPI 保持 Active
    E->>F: vgic_pmu_pend：置 pending 位
    F->>F: 选中 23，清掉 pending 位（修改前不清）
    F->>LR: HW | pINTID 23 | vINTID 23，Pending
    G->>LR: ack：Pending → Active
    Note over F,LR: 修改前：下次 flush 又提交 23，<br/>合并成 Pending+Active，或列出一个幽灵中断
    G->>LR: EOI / deactivate
    LR->>PMU: 经 HW 链接停用物理 PPI
```

```mermaid
sequenceDiagram
    participant G as guest
    participant F as vgic_flush
    participant LR as ICH_LR（HW=1，Active）
    participant P as 物理 INTID
    G->>F: 写 GICR_ISPENDR0 bit 23（或直通 SPI 在竞争里再次触发）
    F->>LR: vgic_lr_place：同号的 HW 槽是 Active，不放
    F->>P: vgic_lr_hw_held → 置物理 pending
    Note over P: 物理 INTID 仍是 Active，不会提前触发
    G->>LR: deactivate
    LR->>P: 经 HW 链接停用
    P->>F: 物理中断再次触发，走正常注入
```

## host 测试

`tests/host/vgic_lr_place_test.c` 测的是共享的 `vgic_lr_place`：

- HW Active 23 加软件 want 23、加 HW want 23：不出现 HW Pending+Active，槽不变，want 不放；
- 软件 Pending 或 Active 的 23 加 HW want：只有物理链接还在才算放进去，同一个 vINTID 只占一个槽；
- 对照：HW 槽只有 Pending 时照常合并；
- 被挤出的 HW 项带着 pINTID 交回，即使同一轮里同一个 vINTID 的手动 pend 又被列出；
- `vgic_lr_hw_held` 正好给出被 Active HW 槽挡回来的 want 和那个槽的 pINTID；
- 原有的“HW want 合并进 Active 的 HW 槽”用例改成期望 want 等待。

RED（`b8b928b3`）：develop 上 `make host-test` 失败 8/423，正好是新加和改动的断言。

## 门禁

最终版本：fix `3bc1616f`、test `576a2755`（`rk3588-gates/lrst/gate/sum` 里 “final version” 之后的行）。

| 项目 | 平台 | 次数 | 结果 |
|---|---|---|---|
| `make host-test` | 本机 | 1 | rc=0，98 行 PASS、0 行 FAIL、san=0 |
| `make test` | QEMU（D） | 2 | rc=0，每次 58 个场景 ALL PASS，PASS/FAIL 行与上一片基线相同 |
| `make test-linux` | QEMU（D） | 3 | rc=0，`Linux XVM PASS` |
| `make test-soak` | QEMU（D） | 1 | rc=0 |
| `optee-check dm_tee` | QEMU（D） | 1 | rc=0 |
| 探针：PMU 手动 pend 交接（probe-npie-final） | QEMU（D），临时探针 | 1 | rc=0：40 次手动 pend 都被 Active 的 HW 槽挡回、交给物理 PPI，40 次都在 guest 停用后重新送达；Pending+Active 0；LR 一直是 `0xb0c0001700000017`（HW Active）；新槽数等于 EL2 收到的 PMU 中断数（900/900） |
| 探针：直通 SPI 交接（probe-spi-final） | QEMU（D），临时探针 | 1 | rc=2，但**探针本身通过**：SPI 37 在 HW 槽 Active 时被重新 pend 3 次，每次 `deactivated after 1 flushes … (maint +0)`，之后只列出一次。失败的是门禁里紧跟着的 edu_dma 中断计数断言：探针多加了 3 次中断，计数是 7 = 4 + 3 |
| Linux 门禁加计数探针，develop `1bc0d58b` | RK3588，1 次断电重启 | 1 | 600 个新槽 / 600 次溢出，Pending+Active 0，guest `arm-pmu` 602（60.1M cycles）；两个 VM 应答，PMU 采样正常 |
| Linux 门禁加计数探针，fix `ecf1d5ff` | RK3588，1 次断电重启 | 1 | 600 / 600，Pending+Active 0，guest `arm-pmu` 601（60.1M cycles）；两个 VM 应答，PMU 采样正常 |

- **板子上 develop 没有复现这个 bug**：在这个负载下，develop 和修复后的版本都是 600 个槽对 600 次溢出，Pending+Active 0。所以板上的结果只说明修复在真实 GIC 上没有带来坏处，不能说明真实 GIC 上原来会出错。
- **两种交接都没有在硬件上跑过**：PMU 手动 pend 和直通 SPI 的交接只有 QEMU 上的临时探针证据。
- 板上跑完后，stage 恢复到 `2dae74ac`，板子回到正常启动。
- 所有日志的故障关键字检查：lin-1..3 和 soak 都是 0；`make test` 每次 18 条命中都是 DEBUG 场景的 PASS 行，与基线相同。

GREEN 阶段的结果（`rk3588-gates/lrst/green/`，跑在审查前的版本上，不是最终的 3bc1616f）：临时探针下正常采样时新槽数和溢出数一致（50/50 到 300/300），Pending+Active 0 次；两次 `make test-linux` 都到 `Linux XVM PASS`。

## 已知缺口

- **QEMU 静默接受 HW Pending+Active**，所以 QEMU 证明不了真实 GIC 上原来会怎样，只能证明 LR 的值和计数对了。RK3588 上 develop 在这个负载下也没有出现多注入，真实 GIC 上的后果仍然没有观察到。
- **两种交接（PMU 手动 pend、直通 SPI）只有 QEMU 上临时探针的证据**，没有硬件证据，也没有固定的门禁步骤。
  2026-12-24 补：直通 SPI 现在有一个固定的门禁步骤，`test-qemu-irqinj` 的 storm：中断不停到来时反复改路由，4000 次一次不丢、不多
  （[改路由报告](2026-12-24-arm-pt-spi-reroute.md)）。但它覆盖的是改路由和跨 PE 失活，**不是这里说的交接**：VM0 每次等上一次既不
  pending 也不 Active 才 pend，HW 槽 Active 时再来一次 pend 的路径走不到，RED 那次带计数的 storm 里 `handoff 0`。所以两种交接仍然
  只有临时探针的证据，没有固定门禁。硬件上也没有跑过：板上的 storm 两次上电都没有跑到，留给下一片。
- **交给物理中断的 pend 在 guest 读 GICR_ISPENDR0 时看不到，写 ICPENDR0 也清不掉**。代码里有 `ponytail:` 注释：
  如果有 guest 依赖这两种行为，就像 `timer_ppi_pend` 那样单独记下来。
- **直通的电平 SPI 在 ICACTIVER 的竞争下可能多出一次伪中断**（上面「交给物理中断」一节说的竞争）。
- **运行期释放直通 SPI 之后**，同一个 INTID 的软件 pend 如果碰到旧的 Active 副本，会丢失。下一个主人不受影响：
  `gic_spi_config` 在 bind 时清掉 pending 状态（`gic_v3.c:229`）。
  2026-12-25 补：「下一个主人不受影响」只对 pending 状态成立。unbind 不撤回原 VM 已装进 LR 的 HW=1 副本，线绑给另一个 VM 后，
  原 VM 能经旧 LR 的 pINTID 动到新主人的线：guest 以 EOImode=0 EOI 由硬件直接 deactivate，不陷入；DIR、ICPENDR / ICACTIVER、
  CPU_OFF 由 EL2 代做，同样提前结束新主人正在处理的中断；旧副本 Active 时再写 ISPENDR 会给新主人送去多余的中断。
  线绑给另一个 VM 之前无害。读代码所得，没有观察到，留给下一片（[spec](../superpowers/specs/2026-12-25-arm-pt-spi-owner.md)）。
  2026-12-25 补（第二条）：已修（`9487bbe0`）。在 QEMU 和 RK3588 上复现了六种情形（eoir、dir、icactiver、ispendr、icpendr、cpu_off），修复前新主人的中断被提前停用或多收一次；现在 EL2 代做的物理动作先在 `pt_lock` 下核对绑定，`vgic_flush` 在释放之后把旧的 HW=1 项改成软件副本，把线给另一个 VM 之前等旧主人正在运行的 vCPU 确认（否则回可重试的 `HC_EBUSY`），见[报告](2026-12-25-arm-pt-lr-withdraw.md)。
- **`vgic.c` 不在任何 host 构建里**：flush 层的改动（清 pending 位、放回、交给物理中断）只有门禁覆盖。Linux 门禁只检查
  PMU 中断到了，不检查中断数和溢出数是否相等；计数只靠临时探针看过。
- **没有取到 GIC 规范原文**（ICH_LR<n>_EL2，IHI 0069）：合并规则的依据是 KVM（`vgic-v3.c:130`、`vgic-mmio.c:346`）和 bao
  （`src/arch/armv8/vgic.c:249`）的源码。xvisor 和我们修改之前一样，把 Pending OR 进已有的 LR。
  2026-12-24 补：取到了一部分原文（IHI 0069G，见[改路由报告](2026-12-24-arm-pt-spi-reroute.md)）：§12.4.6 的 HW 位说明 guest 失活时
  按 pINTID 向 Distributor 发失活请求，§6.2 说关联的物理中断随之失活，§4.1.1 允许 SPI 由另一个 PE 失活。HW=1 的 LR 不写成
  Pending+Active 这条合并规则本身，在取到的这几段里没有直接的条文，仍以 KVM 和 bao 的源码为依据。
