# HV-023a 验证缺口：guest Stage-1 MMU 非恒等取指（H-176）切片报告

> 版本：`feature/hv023a-stage1-mmu-verification`（2026-11-28）。Quality Loop 验证缺口，
> 只加 `mmio_isv0_mmu` SVM 用例，不改 EL2 生产代码。设计/计划：
> [spec](../superpowers/specs/2026-11-28-hv023a-stage1-mmu-verification-design.md)、
> [plan](../superpowers/plans/2026-11-28-hv023a-stage1-mmu-verification.md)。
> Linear [H-176](https://linear.app/jamestam/issue/H-176/hv-023a-验证guest-stage-1-mmu-开启时的-isv0-非恒等取指)。

## 结论

**H-176 关闭条件达成：正向 QEMU 输出存在，反向（关掉 VA/IPA 修复）失败。**
ISV=0 非恒等取指路径在真实硬件 MMU 下得到证明：guest Stage-1 开启、`VA 0x89000034 ≠
IPA 0x09000034`，`AT S12E1R` 走 guest 页表返回正确 PA，`FAR` 是高位 VA、`HPFAR` 是 IPA，
取指完成校验与回填。EL2 生产代码零改动。

## 变更

| 文件 | 内容 |
|---|---|
| `tests/svm/cases/mmio_isv0_mmu.c`（新） | Stage-1 MMU 开启的 guest：三个 1 GB 块，Device 块 `VA 0x80000000→IPA 0x0`，经 `0x89000034` 做 post-index store/load |
| `tests/svm/expect/mmio_isv0_mmu.txt`（新） | expect 行 |
| `Makefile` | `SVM_CASES` 增 `mmio_isv0_mmu`；新增 `test-qemu-mmio-isv0-mmu` 并入 `test` 聚合；该用例加 `-mgeneral-regs-only` |

## 发现与修复（实现中）

编译器把 Stage-1 表初始化向量化成 `ldr q0`/`str q0`（SIMD），但 guest 未使能 FP/SIMD
（`CPACR_EL1.FPEN=0`），导致 trap。与 `ctxsw`/`s2perm_survivor` 同因，用
`-mgeneral-regs-only` 禁止 guest 用 v0-v31，修复后用例通过。

## 门禁（实际运行）

- 正向：`make test-qemu-mmio-isv0-mmu` 全 PASS（`SVM: ISV0 MMU on`、store/load ok、
  `svm_done(0)`）。
- 反向（受控红）：临时把 `mmio_handle_insn` 的 dispatch 从 `info->ipa` 换成 `fault->far`
  后，`mmio_isv0_mmu` **失败**（`0x89000034` 无设备），而 VA=IPA 的 `mmio_isv0` 仍 PASS。
  证明本用例对 VA/IPA 分离敏感。已复原。
- `make test`：exit 0，25 组 `ALL PASS`（新增 `mmio_isv0_mmu`；`pause_fault` 仍为预期受控红）。
- `make test-linux`：exit 0，`Linux XVM PASS`。

## 未完成 / 风险

- `L1[2]` 执行页观察、跨 4 KB Stage-1 页的 pair、guest Stage-1 走表的异常路径仍不在本片。
- 只覆盖 Device 块正路径；H-176 关闭，HV-023a 能力的其余边界（ISV=0 全形态）已在
  `mmio_isv0`/`mmio_isv0-vm1` 覆盖。
