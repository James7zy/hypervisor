# HV-024 AArch64 load/store 解码：切片报告

> 版本：`feature/hv024-insn-decode` @ `47a4c3c`（2026-11-27）。范围锁：ISV=0 的写回
> 单寄存器与 `LDP/STP/LDPSW` 纯解码。设计/计划：
> [spec](../superpowers/specs/2026-11-27-hv024-insn-decode-design.md)、
> [plan](../superpowers/plans/2026-11-27-hv024-insn-decode.md)。
> Linear [H-150](https://linear.app/jamestam/issue/H-150)。**不关闭 H-150**：生产接入
> （取指 + MMIO 转发）归 HV-023。

## 结论与边界

**解码器与表驱动 host 验收完成，独立测试专家两轮复核通过；未发现剩余功能缺陷。**
本片只交付纯逻辑模块，没有生产调用者：`insn_decode.c` 不在内核构建里，硬件行为要在
HV-023 接线后验证。因此这是「组件可合入」，不是「MMIO trap 能力可关闭」。

## 提交

| 提交 | 内容 |
|---|---|
| `c857f2c` | spec/plan（关卡①） |
| `49bc268` | T1 RED：表驱动测试 + 桩实现，`make host-test` 断言失败 |
| `228e33f` | T2 GREEN：解码器实现 |
| `888e97d` | 自查修正：LDPSW 访问宽度 4 字节 |
| `272d5d1` | 独立复核修复：LDPSW 缩放 4、LDRS* Wt（`reg_size`） |
| `47a4c3c` | 覆盖补齐：32-bit pair offset、B/H 单寄存器、bit21 拒绝 |

## 覆盖

- Pair：32/64-bit 与 LDPSW × offset/pre/post，含真实汇编字
  `0x69DFE758`（#252）、`0x68E073BB`（#-256）。
- 单寄存器 pre/post：B/H/W/X、零扩展 load、符号扩展到 Xt（LDRSB/LDRSH/LDRSW）与
  到 Wt（LDRSB/LDRSH），真实字 `0x38C0CF59`、`0x78DF379B`。
- 拒绝：SIMD/FP（V=1/opc=3）、STGP、unsigned-offset、register-offset、exclusive、
  保留 idx/opc、opc=11 size 2/3、bit21=1、WnR 矛盾、NULL 输出。
- 输出字段：`valid/is_write/pair/sign_extend/post_index/size/reg_size/rt/rt2/wb_imm`。

## 门禁（实际运行）

- `make host-test`：exit 0；`insn_decode PASS (315 assertions)`。
- `make test`：exit 0，22 ALL PASS（唯一 FAIL 为 `pause_fault` 的预期受控红）。
- `make test-linux`：exit 0，`Linux XVM PASS`。
- 独立测试专家（未改代码）：第一轮发现 D1（LDPSW 缩放 8→4）与 D2（LDRS* Wt 漏支持）；
  修复后第二轮确认两项关闭，并用 53 条汇编器生成用例独立对拍，0 失败。

## 未完成 / 风险

- **生产接入未做**：取指令（guest VA/IPA）、MMIO trap 转发、QEMU 硬件场景属 HV-023；
  本片无生产调用者，不宣称端到端 MMIO 模拟。
- `reg_size` 为回填提示字段：调用方负责按 `sign_extend` 与 `reg_size` 扩展/截断。
- 真机未验；解码器是纯逻辑，硬件语义由 HV-023 接入时按 ARM ARM 复核。
