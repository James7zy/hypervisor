# HV-023a 验证缺口实施计划：Stage-1 MMU 非恒等取指 SVM 用例

[设计](../specs/2026-11-28-hv023a-stage1-mmu-verification-design.md)，基线 `f303266`，
分支 `feature/hv023a-stage1-mmu-verification`。范围锁：单切片、只加 `mmio_isv0_mmu`
SVM 用例 + 装配，不改 EL2 生产代码。Quality Loop 关闭条件按 H-176：正向 QEMU 输出 +
反向受控红。

## T1：guest 用例 `tests/svm/cases/mmio_isv0_mmu.c`

- 在 `.bss` 放 4 KB 对齐的 Stage-1 表；用 1 GB 块（L1）表达两段映射，T0SZ 取覆盖
  `0x0–0xFFFFFFFF` 的值（4 KB granule）。
  - 恒等块：`VA 0x40000000`（1 GB）→ `IPA 0x40000000`，Normal WB、可执行。
  - Device 块：`VA 0x80000000`（1 GB）→ `IPA 0x00000000`，Device-nGnRnE。
- 写 `MAIR_EL1`（attr0 Device、attr1 Normal WB）、`TCR_EL1`（TG0=4 KB、T0SZ、IRGN0/ORGN0/SH0）、
  `TTBR0_EL1`=表基址；`dsb ish` 后置 `SCTLR_EL1.M=1`，`isb`，`tlbi vmalle1`。
- 先打印 `SVM: ISV0 MMU on`，再经 `VA 0x89000034` 做 post-index store（写 0x12）与
  post-index load，校验写回基址 `0x89000038` 与回读值 `0x12`，打印
  `SVM: ISV0 mmu post-index store ok` / `SVM: ISV0 mmu post-index load ok`，
  `svm_done(0)`。
- 复用 `svm_lib.h` 的 `svm_puts`/`svm_done`；指令形态照抄 `mmio_isv0.c` 的 `post_store`/
  `post_load`，只把基址换成 `0x89000034`。

## T2：Makefile 与 expect 装配

- `SVM_CASES` 增加 `mmio_isv0_mmu`；新增 `test-qemu-mmio-isv0-mmu` 目标
  （`test-svm-build`，`SVM_BIN=…/svm-mmio_isv0_mmu.bin`，
  `sh tests/run_svm_test.sh tests/svm/expect/mmio_isv0_mmu.txt`）。
- 新增 `tests/svm/expect/mmio_isv0_mmu.txt`：`[hv] Hello from EL2`、
  `SVM: ISV0 MMU on`、两条 ok、`SVM HVC: done (x1=0x0)`。
- 把 `test-qemu-mmio-isv0-mmu` 并入 `test` 聚合目标。

## T3：正向 + 反向受控红 + 回归

- `make test-qemu-mmio-isv0-mmu` 全 PASS。
- 反向：临时把 `mmio_handle_insn` 的 `info->ipa` 换成 `fault->far`（或临时在
  `guest_insn_fetch` 破坏翻译），确认用例失败（受控红）；复原。
- `make host-test`、`make test`、`make test-linux` 回归 green。

## T4：收尾

- 切片报告 + devlog；Linear H-176 同步正向/反向证据，由架构师按关闭条件裁定关闭或保留。
- 线性合回 `dev`，删除 feature 分支；不 push master。

## 预期同步清单

- 新：`tests/svm/cases/mmio_isv0_mmu.c`、`tests/svm/expect/mmio_isv0_mmu.txt`。
- `Makefile`：`SVM_CASES`、`test-qemu-mmio-isv0-mmu`、`test` 聚合。
- spec/plan/report/devlog；不触碰 EL2 生产代码、`data_abort*`、stage-2。
