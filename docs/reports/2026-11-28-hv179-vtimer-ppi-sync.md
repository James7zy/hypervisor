# H-179：转发 MMIO block/wake 丢失 vtimer —— 修复尝试 1

> 日期：2026-11-28。分支 `feature/hsm007-io-req`（未合入）。Linear
> [H-179](https://linear.app/jamestam/issue/H-179/quality-forwarded-mmio-blockwake-loses-vm1-cpu1-vtimer-rcu-stall)。
> 设计见 [spec](../superpowers/specs/2026-11-28-hv179-vtimer-ppi-sync-design.md)。

## 结果

- 修复：`vgic_sync_timer_ppi()` 在 `vcpu_arch_load()/resume()` 的
  `vgic_restore()` 后，按当前 vCPU 的 `g_vgicr[..].isenabler0` 同步物理 PPI 27；
  `VGICR_ICENABLER0` 清除 bit 27 时关闭物理 PPI。
- 验证：HSM-007a 的 Linux gate 连续 10 次 = **4/10 PASS**（基线 5/10）。修复不足以
  消除失败。
- 提交：`34b112a`（保留在分支，不合并）。

## 结论

per-pCPU 的物理 PPI 使能与 per-vCPU 的 guest 使能位不同步是**一个真实问题**，但
不是该 flake 的完整根因。下一步需在 EL2 侧取证，候选：

1. `timer_ppi_active`（物理 PPI 的 active 状态）在共享 pCPU 的 per-vCPU 保存/恢复；
   一个被错误置 active 的 PPI 在 deactivate 前不会重新触发。
2. `vgic_save/restore` 的 LR0（vtimer HW 转发）与 guest 的 EOI/active 在
   block/wake 交错时的丢失。
3. blocked vCPU 的 CNTV 影子在 put/resume 之间的恢复；`el2_timer_rearm` 只覆盖
   `VCPU_BLOCKED`，不覆盖 `VCPU_BLOCKED_IO`（其 deadline 依赖 resume 时电平重升）。
4. 共享 pCPU 上两个 VM 的 vtimer/PPI 交互（ADR-0019 记录过的 shared-timer gap）。

## 下一步

在 `VCPU_BLOCKED_IO` 的 block/wake 路径上加临时 EL2 计数/转储（CNTV_CVAL/CTL、
ICH_LR0、PPI 27 的 active/enable、pCPU 与 vCPU），复现一次失败后定位丢失点；
再提出修复并做 10 次稳定性验证。在此之前 HSM-007a 不合入，H-148 保持 In
Progress。


## 尝试 2：SGI LR 优先级（0xA0 → 0x80）

临时 EL2 追踪（已移除）显示失败轮的真实形态：`poweroff -f` 后 guest 停在 SMP
stop；stop 的 SGI（intid 1）在 LR2 持续 pending、优先级 0xA0；vtimer LR0 也是
0xA0 且 250 Hz 持续触发；guest CPU1 一直取 timer，不取 SGI。等优先级下 vGIC 的
LR 选择让 LR0 饿死 LR2。

- 修复：`vgic_sgi_place.c:sgi_lr_encode` 的 SGI 优先级改为 0x80（高于 vtimer）。
- host `vgic_sgi_place` 测试通过。
- 10 次 Linux gate：**7/10**（基线 5/10；尝试 1 4/10）。仍有 3 次
  poweroff 超时 / RCU stall。
- **2-strike**：两次修复（PPI 同步、SGI 优先级）后仍非确定 → 按项目规则停止本
  切片；分支 `feature/hsm007-io-req` 保留（含 test/feat/docs、两次修复与追踪结论），
  不合入 `dev`；交用户裁决后续方向。


## 回退与正确方向

- 两个工作区都被 SVM 回归否决：resume 的 PPI 同步破坏 ctxsw 时序；load 的 PPI 同步
  关掉 SVM vtimer 的物理 PPI；SGI 0x80 违反 guest 的 GICR 优先级（ctxsw 的
  active-priority 检查）。
- 回退提交 `ddbad1a`；保留 `ICENABLER0` 关闭物理 PPI 的正确性修复与 gate 的
  `[hv]` 过滤。最终 `make test` 27 组 ALL PASS（唯一受控红 pause_fault）。
- HSM-007a 的 Linux gate 回到基线 flake（约 5/10），继续不合入。

**正确方向**：SGI LR 的优先级应取自 guest 的 GICR IPRIORITYR（不是硬编码
0xA0/0x80），vtimer LR0 同理；等优先级的选择取决于 QEMU vGIC 的 LR 扫描顺序
（需查 `qemu/hw/intc/arm_gicv3_cpuif.c` 的 IAR 选择），必要时调整 LR 分配/顺序，
而不是违反 guest 的优先级语义。


## 尝试 3：LR 顺序重排（SGI → LR0/1，timer → LR2，SPI → LR3）

按 [spec](../superpowers/specs/2026-11-28-vgic-lr-order-design.md) 实现并独立
复核通过（关卡① APPROVE_WITH_CHANGES，问题已纳入 spec）：

- 全部索引点（注入、SPI 影子/重载、SGI 放置、save/restore、注释、ADR-0010
  修订、ADR-0001/0019 与 reference 文档引用）按新映射更新。
- `make host-test` 通过；`make test` 27 组通过（ctxsw/vtimer 保持）。
- objdump 确认 gate 链接的 `vgic.o` 已使用 `ich_lr2/3` 新映射，排除「没跑到新
  代码」。
- 10 次 Linux gate：**5/10**，与基线相同。5 次失败形态完全一致：`poweroff -f`
  后 30 s 内无 `PSCI: VM1 SYSTEM_OFF`，输出停在 `poweroff -f`。

**结论**：LR 顺序假说被证伪。等优先级下「LR0 timer 饿死 LR2 stop SGI」不是
该 flake 的机制，或至少不是唯一机制。代码已回退（`git stash` 保留：
`hv179 attempt3 lr reorder`），不进入 `dev`。

**后续取证方向**（按优先级）：

1. 挂起时 VM1 guest 是否 RCU stall、卡在哪个 CPU（串口输出被 `poweroff` 前的
   静默吞掉，需要 gate 在超时时保留完整 guest 日志/加 `panic` 参数）。
2. 同一时刻 EL2 侧现场：每个 vCPU 的 CNTV_CTL/CVAL、PPI 27 的 enable/active、
   四个 LR 的 state/INTID、`VCPU_BLOCKED_IO` 的 wake 是否发生。
3. `VCPU_BLOCKED_IO` 的 deadline 重装（`el2_timer_rearm` 只覆盖 `VCPU_BLOCKED`）
   与 HSM io_req DONE 后 `vcpu_arch_io_complete` 的 resume 路径。

## 尝试 4：根因（io_req block 的 put 与自重选不对称）与修复

### 证据链

1. **可复现**：VM1 跑完 io_req 路径后，在两核计时器负载下 shell 的 `sleep 3`
   永久不返回（4/6 次）；同一负载但去掉 `/hsm_test`（不触发转发）8/8 通过。
2. **挂起现场**（EL2 shell `stats`）：两个 VM 的 vCPU0 计数（WFX/IRQH/KICK）完全
   冻结，vCPU1 继续跑；guest 打印 RCU stall，NMI backtrace 显示 CPU0 停在
   `default_idle_call`——idle 后再没有被唤醒，不是忙死。
3. **定时器现场**（临时 `tdbg`）：VM1 vCPU0 处于 BLOCKED 时
   `cntv_ctl=0x7`（ENABLE|IMASK|ISTATUS）、`cval` 早已过期，CNTHP 未武装
   （`ctl=0`）。IMASK 不是 guest 状态：EL2 自己 put 时写入的屏蔽位进了影子。
4. **探针**：`mmio_forward` 里的 `vcpu_arch_put(v)` 之后，调度器的自重选分支
   （`v == prev`）假定硬件仍属于该 vCPU，直接再次进入 guest 而**跳过 resume**。
   put 已把 CNTV 屏蔽，于是 guest 带着被屏蔽的定时器运行；之后一次 put 把
   `0x7` 存进影子，resume 再写回硬件，定时器永久失效。该 vCPU 随后 WFI，
   `bg_deadline` 只认 `ctl == ENABLE`，没有任何唤醒源。

### 修复

- `mmio_forward` 不再在阻塞点 put；`BLOCKED_IO` 由调度器在**真正切走**时保存
  （此时硬件仍属于该 vCPU），且该路径紧接着必然 resume 新 vCPU。
- 调度器的切走条件从 `state == RUNNABLE` 扩展为 `RUNNABLE || BLOCKED_IO`
  （`BLOCKED` 已由 `vcpu_arch_block` 保存）。
- host 测试：`data_abort_test` 期望改为 block 点不 put；`sched_test` 新增
  BLOCKED_IO 切走保存用例（77 断言）。

### 结果

- `make host-test` 全绿；`make test` 26 ALL PASS + 1 VSPI ALL PASS（唯一受控红仍
  是 pause_fault 负例）。
- HSM-007a 的 Linux gate 连续 10 次：**10/10 PASS**（基线 5/10）。
- 未验证：RK3588 真机（硬件 vGIC/定时器路径不同）；本次修复不改 vGIC LR 顺序，
  也不改变 `bg_deadline` 只覆盖 `VCPU_BLOCKED` 的设计。
