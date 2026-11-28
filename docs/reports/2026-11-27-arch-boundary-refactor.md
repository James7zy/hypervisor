# 架构重构报告：ISA 编码移出 common/

> 2026-11-27。分支 `refactor/arch-boundary`，基线 `2d466b7`。用户发起。
> Linear [H-177](https://linear.app/jamestam/issue/H-177/arch-isa-编码移出-commons2-tableinsn-decode)。
> 决策：[ADR-0015](../adr/0015-arch-boundary-core-vs-arch.md) 新增
> 「ISA 编码归属」；[ADR-0025](../adr/0025-stage2-allocator-and-vcpu-scoped-fault.md)
> 路径修订。

## 问题

`common/` 里有两块语义上属于 ARM64 的纯 C 编码：

| 文件 | 内容 | 为什么之前放在 common |
|---|---|---|
| `common/mmu/s2_table.c` | ARMv8-A Stage-2 描述符、1 GB/2 MB/4 KB granule、S2AP/XN/MemAttr | “纯算术、无 asm/arch 头，host 可测”，ADR-0025 接受 |
| `common/io/insn_decode.c` | AArch64 load/store 指令解码（HV-024） | 同上，host 测试直接编译 |

ADR-0015 的检查只抓写法（asm/sysreg/BOARD_/arch 头），抓不到“纯 C 但语义是某 ISA”
的代码；2026-11-09 的一次本地总体 review（未入库）也把 `s2_table` 列为已知语义耦合。x86 link-check 只能
证明“能编译/链接”，不能证明这些数据语义可移植。

## 变更

1. `s2_table.c` + `s2_table.h` → `hypervisor/arch/arm64/mmu/`；
   `stage2.c`/`stage2_build.h`/`s2_table.c` 改为同目录 `"s2_table.h"`。
2. `insn_decode.c` + `insn_decode.h` → `hypervisor/arch/arm64/vmexit/`；
   `data_abort_mmio.c`/`insn_decode.c` 改为同目录 `"insn_decode.h"`。
3. `hypervisor/Makefile` 从 `hv-objs` 移除两项；`arch/arm64/Makefile` 的
   `arch-objs` 增加 `mmu/s2_table.o`、`vmexit/insn_decode.o`。
4. host 测试仍编译同一份 arch 源文件：`s2_test`/`stage2_build_*` 增加
   `-Ihypervisor/arch/arm64/mmu`；`insn_decode_test`/`data_abort_test` 使用
   `-Ihypervisor/arch/arm64/vmexit`。
5. ADR-0015 新增「ISA 编码归属（2026-11-27）」并更新已知耦合表；ADR-0025 路径修订。
6. `check-arch-boundary.sh` 增加 `isa-encoding` 规则，防止 `S2_ATTR_`/`S2_PROT_`/
   `S2_XN`/`s2_table`/`s2_map` 等/`insn_decode` 再流入非 arch 代码；新增
   `tests/check_arch_boundary_rule_test.sh` 自检（合成泄漏必须被抓到，干净文件必须通过）。

## 验证（行为不变）

| 门禁 | 结果 |
|---|---|
| `make host-test` | exit 0；s2 108、stage2 21061/20047、insn_decode 343、data_abort 852/0、io_req 119、其余不变 |
| `make test` | exit 0；24 组 `ALL PASS`（`pause-fault` 受控红按预期反转） |
| `make test-linux` | exit 0；`Linux XVM PASS` |
| `check-arch-boundary` | PASS（含新 `isa-encoding` 规则） |
| `make test-x86-stub` | PASS；x86 构建不再编译 ARM 编码模块 |
| `check_arch_boundary_rule_test` | PASS；规则自检（独立复核发现的假阴性修复） |

搬移只改路径/包含/对象列表；编译进镜像的源文件内容与搬移前一致，host 测试也仍是
同一份源文件，因此没有行为变化。

## 未做 / 后续

- `common/vm/vm_configs.c` 仍是板级配置（ADR-0008 的永久豁免）。把它移到
  `arch/arm64/board/qemu_virt/` 并经 `vm_arch_config()` 钩子提供，是下一刀候选；
  本片不动，避免把“文件搬移”扩成 VM 初始化接口改造。
- 设备/MMIO 路径复查：`common/io/mmio.c`（总线）与 `common/io/io_req.c`（ACRN ABI）
  是 ISA 中立；`arch/arm64/vgic`、`dm/vuart.c` 是设备/架构实现，按 ADR-0015 第 6 条
  留在原位。没有发现其他 ISA 编码混入 common。
- 历史 spec/plan/report 里的旧路径不改（ADR-0015 的既有约定）。
