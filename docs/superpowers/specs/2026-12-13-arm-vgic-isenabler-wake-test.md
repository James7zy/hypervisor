# ARM vGIC：用例覆盖 GICD_ISENABLER 唤醒别的 vCPU

日期：2026-12-13 · 架构：ARM64 · 范围：`tests/svm/cases/psci.c`（只改用例）

- 来源：[IROUTER 一片](2026-12-01-hv042-arm-irouter-design.md)「不做」里的「`ISENABLER` 刷新所有 vCPU 的路径没有专门测试」（关卡②评审 M1）
- 风险：R2（vGIC 测试；产品代码不变）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

guest 写 `GICD_ISENABLER` 后，`vgic_post_run` 调 `vgic_vm_refill`，对每个有 pending SPI 的非 OFF vCPU 调 `vgic_post_flush`：当前 vCPU 直接 flush，别的 pCPU 上的就 kick。被 kick 的 pCPU 在中断处理里 `vgic_flush`，放进 LR 后 `sched_wake` 阻塞中的 vCPU。IROUTER 那一片的用例里，vCPU1 每次 resume 都会 flush，所以旧的「只刷 vCPU0」也能通过，这条路径一直没有被单独测到。`psci` 用例里 vCPU1 本来就会在 pCPU1 上用 CPU_SUSPEND 阻塞，可以在这里构造。

决定（2026-12-13）：补用例，不改产品代码。

## 设计

在「GICR_ISPENDR0 唤醒」之后再加一轮握手（标志 13、14、15）：

1. vCPU0 把 SPI 43 路由给 vCPU1（`IROUTER` = 1）、设为 Group 1、确保它是禁用的，然后让 vCPU1 第三次 CPU_SUSPEND（标志 14）；
2. vCPU0 等 pCPU1 进入空闲后写 `GICD_ISPENDR1`。SPI 43 进入 vCPU1 的 pending 集合；没有使能，flush 不放它，不应送达（标志仍为 14）。`vgic_inject_spi` 不看使能，照样 `sched_wake` 目标，所以 vCPU1 的 CPU_SUSPEND 会提前返回（PSCI 允许这种虚假唤醒）。vCPU1 因此循环：屏蔽中断，标志仍为 14 就再次 CPU_SUSPEND，解除屏蔽，直到收到 SPI。屏蔽是为了不让送达落在检查和调用之间，否则 vCPU1 会挂起不醒；
3. vCPU0 再等一会儿（vCPU1 重新阻塞），然后写 `GICD_ISENABLER1`。这时 vCPU1 真正处于阻塞，必须由 refill 的 kick → `vgic_flush` → `sched_wake` 唤醒并收到 SPI 43（handler 置标志 15）。

设计模式：沿用 `psci` 现有的 `sec_flag` 握手，不新增结构。

## 验证

- `make test` rc=0（D 主机，第一版 431ea5b0，`pause_confirm` 故障注入轮按设计报 FAIL）；按审查改成循环重新挂起后，`test-qemu-psci` 连跑两次通过（产品代码与 develop 相同）。
- 变异 (a)：`vgic_vm_refill` 只处理 vCPU0（旧行为）：「GICD_ISENABLER woke blocked vCPU1」FAIL。
- 变异 (b)：去掉 `vgic_flush` 末尾的 `sched_wake`：同一行 FAIL。两个变异下 vCPU1 都一直阻塞，其后依赖 vCPU1 的各行也连带 FAIL。（审查发现第一版没有循环重新挂起，ISENABLER 落下时 vCPU1 是在运行的，测不到这一条。）

## 不做

- 与 WFI 阻塞的组合：WFI 阻塞前会检查 `vgic_spi_any`，有未使能的 pending SPI 时不阻塞（IROUTER 一片记的情况），本用例用 CPU_SUSPEND 避开它。
- 两个 vCPU 并发写同一条 IROUTER（IROUTER 一片的 M4）。
