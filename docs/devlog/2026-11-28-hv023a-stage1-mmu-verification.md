# HV-023a 验证缺口 — mmio_isv0_mmu SVM 用例（Stage-1 非恒等取指）

> 2026-11-28。Quality Loop 验证缺口，Linear [H-176](https://linear.app/jamestam/issue/H-176)。
> 设计：[spec](../superpowers/specs/2026-11-28-hv023a-stage1-mmu-verification-design.md)；
> 报告：[slice report](../reports/2026-11-28-hv023a-stage1-mmu-verification.md)。

## 是什么

补上 HV-023a ISV=0 取指路径缺的最后一块 QEMU 证据：guest **Stage-1 MMU 开启、设备访问
VA≠IPA** 时，`AT S12E1R` 真正走 guest 页表，`FAR` 是高位 VA、`HPFAR` 是 IPA，取指路径完成
校验与回填。之前只有 Stage-1 关闭（VA=IPA）的证据。本片只加测试，不改 EL2 生产代码。

## 怎么用

```sh
make test-qemu-mmio-isv0-mmu   # 单独跑；已并入 make test 聚合
```

## 怎么工作

guest 自建 4 KB granule Stage-1 表，三个 1 GB 块：

| VA 块 | IPA | 属性 | 用途 |
|---|---|---|---|
| `0x00000000` | `0x00000000` | Device, XN | `svm_puts` 开 MMU 后仍能到 vuart（`0x09000000`） |
| `0x40000000` | `0x40000000` | Normal, 可执行 | 代码 + 栈（恒等） |
| `0x80000000` | `0x00000000` | Device, XN | 被测的非恒等窗口 |

配置 `TCR_EL1`（T0SZ=25、TG0=4 K）、`MAIR_EL1`、`TTBR0_EL1`，置 `SCTLR_EL1.M=1` 开 MMU 后，
经 `VA 0x89000034`（Device 块映射到 vuart IFLS 的 `IPA 0x09000034`）做 post-index store/load，
校验写回基址 `0x89000038` 与回读值。vuart 不在 Stage-2，访问 fault 到 EL2，走 ISV=0 取指路径。

## 怎么验证

- 正向：`make test-qemu-mmio-isv0-mmu` 全 PASS，guest 以 `svm_done(0)` 结束。
- 反向（受控红）：临时把 `mmio_handle_insn` 的 dispatch 从 `info->ipa` 换成 `fault->far`，
  本用例失败（`0x89000034` 无设备），而 VA=IPA 的 `mmio_isv0` 仍 PASS —— 证明本用例对
  VA/IPA 分离敏感，不是假阳性。

## 已知边界

- 只覆盖 Device 块正路径；`L1[2]` 执行页观察、跨 4 KB Stage-1 页的 pair 仍不在本片。
- guest 用例编译加了 `-mgeneral-regs-only`：否则编译器会把 Stage-1 表初始化向量化成
  `q0/d0` 访问，而 guest 未使能 FP/SIMD（`CPACR_EL1.FPEN=0`），会 trap。
