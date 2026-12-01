# HV-019/通用：直通中断表（PTDEV）—— 切片报告

> 日期：2026-12-01。Linear [H-228](https://linear.app/jamestam/issue/H-228)（父票 HV-019 / H-142）。
> 设计见 [spec](../superpowers/specs/2026-12-01-hv019-ptdev-common-design.md)，模型见
> [ADR-0033](../adr/0033-generic-virq-core.md)（本片加了修订），原理见 [devlog](../devlog/2026-12-01-hv019-ptdev-common.md)。

## 交付

| commit | 内容 |
|---|---|
| `469457f` | host `ptdev_test`（56 项）；`virq_test` 改为“首个脉冲认领”“PTDEV 电平线 EOI 转发”“`virq_release`”；`intid_owner_test` 加精确释放；Makefile 规则与两个测试的钩子桩 |
| `ee5b11f` | `common/irq/ptdev.c` + `include/ptdev.h`；`intid_owner_release`；`virq_release`；`virq_pulse` 锁内认领（PTDEV 除外）；`virq_eoi` 的 PTDEV 分支；新钩子 `vm_arch_ptdev_eoi`（arm64 空、x86 桩）；gic-terms 豁免（XL-010） |

## 验证

- RED（测试提交）：只有编译失败（`intid_owner_release` 隐式声明）——新 API 尚不存在。评审指出这种
  RED 只证明“接口不存在”，不证明行为（M6）。行为侧唯一实际看到的红：实现初版中自己的 `virq_test`
  计数断言（多加的一次脉冲）失败，修正测试后转绿。
- GREEN（`ee5b11f`）：`make host-test` 全绿（`ptdev` 56 项、`virq` 58 项、`intid_owner` 新增精确释放）；`make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）；`make test-linux` 连跑 3 次均 `Linux XVM PASS`（console 改走“首个脉冲认领”后的路径无回归）。

## 关卡② 评审

独立评审：无 Critical，3 条 Important，全部当场修复（三者目前都潜伏：树内还没有 `ptdev_irq` /
`ptdev_release` 的调用方）。

1. **I1** 与释放竞争的边沿 `ptdev_irq` 会经 `virq_pulse` 把已释放的线重新认领给 PTDEV，之后 assign 与
   DM 注入都被永久拒绝（评审在 scratchpad 里复现）。**已修**：virq 核心不让 PTDEV 经脉冲认领；
   加 host 断言。
2. **I2** `intid_owner_release` 在 `ptdev_lock` 外执行，与另一核的认领交错可写出错位的 owner/vmid。
   **已修**：两项释放都移进 `ptdev_lock`；头文件写明运行期写入由它串行化。
3. **I3** 释放 active 绑定时调用 `vm_arch_ptdev_eoi`，在 x86 上等于解除屏蔽一个已无主的源，仍拉高
   就会风暴（ACRN 移除映射时是屏蔽）。**已修**：释放不调用；静默归 H-236 的物理配置；测试改为断言不调用。
4. **M1** ADR-0033 “电平语义唯一实现处”被 PTDEV 例外打破：**加修订**。**M2** `virq.h` 过时注释：已改。
   **M3** “首个脉冲者终身持有”加 `ponytail:` 注释。**M4** assign 不拒绝非 SPI 号：记入 spec 不做，
   HSM-006 开放前由 arch 或 hypercall 拒绝。**M5** 钩子契约表与 `current-architecture.md` §7 补齐
   （顺带补上漏登记的 `io_complete`/`mem_region`/`gpa2hpa`，指向改为契约表）。**M7** 补“到达后线保持
   拉高”的断言。**M6** 见上。

## 已知缺口

- spec「不做」各项：物理配置与 HW=1 放置、`flags` 带物理号、QEMU 场景（H-236）；assign/release
  hypercall（HSM-006）；ARM 对 HW=0 电平线调用 `virq_eoi`（第一个模拟电平设备出现时）。

## 度量

派发 subagent 1 次（关卡② 评审）；评审打回 0 次（PASS 附 3 条 Important 当场修复）；Linux gate 3/3。
