# HV-043：清理 common 中残留的 ARM 语义 —— 切片报告

> 日期：2026-12-01。Linear [H-204](https://linear.app/jamestam/issue/H-204)。批次
> HV-Isolation-MultiArch（时间盒至 2026-12-21）。依据 [ADR-0032](../adr/0032-multi-arch-targets-and-selection.md)
> 的通用层禁用语义清单；用法见 [devlog](../devlog/2026-12-01-hv043-common-arm-semantics.md)。
> 纯重构，范围就是票面三项 + 边界规则，未另写 spec。

## 交付

| commit | 内容 |
|---|---|
| `d7ae8e7` | 边界规则自检加 9 个 gic-terms 反例；统计 host 测试改为编译 arch 下的 EC 表；统计列名 `SPI`→`LINE` |
| `c9878ca` | EC→退出原因表迁到 `arch/arm64/vmexit/exit_reason.c`；`gic-terms` 规则 + 带票号的临时豁免；`vm.h` 钩子注释改为中性描述；统计字段 `spi`→`line`、钩子参数 `intid`→`virq`、板级钩子 `board_intid_owners_init`→`board_irq_owners_init`、`io_wait.rt` 注释改为 arch 句柄 |

票面三项：

1. `vcpu_exit_reason()` 解码 ESR_EL2.EC → **已移入 arm64**（`arm64_exit_reason`），common 只计数。
2. `io_wait.rt` 的“31 = 零寄存器” → 该约定本来只在 arch 里用；通用头改为“arch 定义的目的寄存器
   句柄”，字段不动（票面允许的“中性句柄”方案，改动最小）。
3. `spi_q` → HV-042 实现尚未开工，按票面**只登记**：作为 `gic-terms` 的临时豁免，注明 HV-042。

边界规则：`check-arch-boundary.sh` 新增 `gic-terms`（`ESR`、`INTID`、`SPI` 及小写形式，出现在
标识符开头或结尾、含复数都算；注释与字符串不计）。临时豁免 6 条：`intid_owner.{c,h}`、
`hypercall.{c,h}`（XL-010），`spi_q.{c,h}`（HV-042）；脚本注明“无票不得加豁免”，并提醒将来
arch 外的 SPI 总线驱动也会撞上此规则。

## 验证

- RED（测试提交，旧脚本）：`FAIL: gic-terms rule missed: unsigned int x = ESR_EC_MASK;`。
- GREEN（`c9878ca`）：
  - `make host-test`：全部通过（`vcpu_stats PASS`、`check_arch_boundary_rule PASS`）。
  - `make test`：rc=0，30 组 `ALL PASS`；`PASS: arch boundary holds`；`test-x86-stub` 链接通过；
    shell 的 `... IRQS LINE MAINT KICK` header 通过。`pause_fault` 受控红照旧。
  - `make test-linux`：`Linux XVM PASS`。

## 关卡② 评审

第一次评审 **BLOCK**，打回 1 次：

1. 规则只在标识符开头匹配，漏掉 `esr`、复数、词尾形式（`MAX_INTID`、`vm_arch_inject_spi`），
   因此 `hypercall.h` 的 `HC_INTID_*`、`vm.c`/`vm_config.h` 的 `board_intid_owners_init` 都没被发现。
   **已修**：正则改为两端匹配并含复数；`hypercall.h` 进 XL-010 豁免；板级钩子改中性名，避免豁免
   `vm.c` 与 `vm_config.h` 两个大文件；自检反例由 4 个增到 9 个。
2. `vm.h` 的 vGIC/SPI 注释未改完。**已改**为中性描述，ADR-0032 残留表同步。
3. `spi_q` 豁免的认领票与 ADR-0032 不一致。**统一为 HV-042**。
4. 将来 arch 外的 SPI 总线驱动会误报：脚本注释写明。
5. 统计列名仍为 `SPI`：**改为 `LINE`**，与字段一致。

## 已知缺口

- 6 条临时豁免，随 XL-010 与 HV-042 删除。

## 度量

派发 subagent 1 次（关卡② 评审）；评审打回 1 次。
