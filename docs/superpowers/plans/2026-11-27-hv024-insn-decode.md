# HV-024 实施计划：AArch64 load/store 解码（ISV=0）

[设计](../specs/2026-11-27-hv024-insn-decode-design.md)，基线 `ec7eb82`，分支
`feature/hv024-insn-decode`。范围锁：单切片、一个会话；不扩到 HV-023 的取指/MMIO 转发。
Delivery Loop 关卡①按本计划执行。

## T1：host 行为 RED

- 新增 `tests/host/insn_decode_test.c`：表驱动，覆盖 spec「支持的编码」与拒绝集。
- `Makefile` 增加 `$(BUILD_DIR)/host/insn_decode_test` 规则与 `host-test` 聚合项，
  直接编译将要新增的 `hypervisor/common/io/insn_decode.c`（同源）。
- 先提交 RED：编译缺符号不算协议 RED 的唯一证据；测试断言必须表达「解码结果与预期不符」。
  `make host-test` 在 RED 状态下失败。
- 新测试只依赖 host 头与 `types.h`，不带任何 ARM 寄存器/内联汇编（arch-neutral）。

## T2：GREEN 最小实现

- 新增 `hypervisor/include/insn_decode.h`（struct + 原型）与
  `hypervisor/common/io/insn_decode.c`（纯函数，无 arch 头）。
- 解码顺序：先匹配 pair 的六种 mask；再匹配单寄存器 pre/post 的四种 mask；
  其余返回 false。WnR 与指令方向矛盾时返回 false。
- 不新增 arch hook、不改 `check-arch-boundary`/x86 stub；`common/` 内不出现
  `*_ELn`/`ICC_*`/board 头。
- 实现只做查表与位域提取，不引入动态分配、浮点或 64 位除法。

## T3：收尾与独立验收

- `make host-test`（含新测试）、`make test`、`make test-linux` 回归。
- 独立测试专家复跑：核对表项、拒绝集、WnR 交叉校验与 arch-neutral。
- 切片报告写入 `docs/reports/`，Linear H-150 同步 commit/gate/报告。
- 线性合回 `dev`（`git rebase dev` + `git merge --ff-only`），删除 feature 分支；
  不 push master。H-150 是否关闭：本片只交付解码器，生产接入在 HV-023，故保持
  In Progress 并在报告写明剩余。

## 预期同步清单

- `hypervisor/include/insn_decode.h`、`hypervisor/common/io/insn_decode.c`（新）。
- `tests/host/insn_decode_test.c`（新）、`Makefile` 的 host 测试规则与聚合。
- spec/plan/报告；不触碰 `mmio_handle_data_abort`、MMIO bus、SVM 用例、x86 stub。
