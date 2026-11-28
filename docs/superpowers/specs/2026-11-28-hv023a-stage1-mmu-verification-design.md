# HV-023a 验证缺口：guest Stage-1 MMU 开启时的 ISV=0 非恒等取指

> **Status:** 设计（关卡①）。日期 2026-11-28。Quality Loop（验证缺口，能力已实现但缺关闭证据）。
> Linear [H-176](https://linear.app/jamestam/issue/H-176/hv-023a-验证guest-stage-1-mmu-开启时的-isv0-非恒等取指)。
> 范围锁：单切片、只加一个 SVM 验证用例；**不改 EL2 生产代码**。

## 背景与事实

HV-023a 的 ISV=0 取指路径分两步：`guest_insn_fetch`（`hypervisor/arch/arm64/vmexit/data_abort.c`）
用 `AT S12E1R` 把 `ELR_EL2` 的 guest VA 经 Stage-1+Stage-2 翻译成 PA，再经 EL2 对 guest RAM 的
恒等映射读指令字；`mmio_handle_insn`（`data_abort_mmio.c`）用 `fault->far` 校验 VA、用
`HPFAR` 派生的 IPA 做 dispatch。**VA 与 IPA 分离的代码已经正确**，host 测试
`data_abort_test` 覆盖了 VA≠IPA 的逻辑。但现有 QEMU 证据全部是 Stage-1 MMU 关闭、VA=IPA：

- `mmio_isv0`：单 VM，Stage-1 关，VA=IPA；
- `mmio_isv0-vm1`：dual，VM1 取指经 EL2 `L1[3]`，仍 VA=IPA；
- Linux gate 只发 ISV=1 设备访问，不触发取指。

**缺的观察**：guest Stage-1 MMU 开启、设备访问 VA≠IPA 时，`AT S12E1R` 真的走 guest 页表并
返回正确 PA；fault `FAR` 是高位 VA、`HPFAR` 是 IPA；取指路径完成校验与回填。这正是 Linux
ioremap 的真实组合，host 用例没有硬件 MMU 走表，不能替代。

## 目标

新增 SVM 用例 `mmio_isv0_mmu`，在真实硬件 MMU 上证明 VA≠IPA 的 ISV=0 取指路径：

1. guest 自建 4 KB granule Stage-1 表：
   - 代码/栈恒等映射：`VA 0x40200000`（2 MB）→ `IPA 0x40200000`，Normal 可执行；
   - Device 块：`VA 0x80000000–0xBFFFFFFF` → `IPA 0x00000000–0x3FFFFFFF`，Device 属性。
2. 配置 `TCR_EL1`（T0SZ、TG0=4 KB）、`MAIR_EL1`、`TTBR0_EL1`，置 `SCTLR_EL1.M=1` 并
   `isb` + `tlbi vmalle1` 后开 MMU。
3. 经 `VA 0x89000034`（Device 块映射到 vuart IFLS 的 `IPA 0x09000034`）做 post-index
   store 与 load，校验写回基址（`0x89000038`）与回读值。
4. 用例印出可区分的正/反向观察行，`svm_done(0)` 结束。

## 非目标

- 不改 `data_abort.c`/`data_abort_mmio.c` 等 EL2 生产代码；只加测试。
- 不覆盖 `L1[2]` 缺失的执行页观察（H-176 建议里作为可选；本片只做 Device 块正路径）。
- 不新增 hypervisor 功能，不碰 stage-2、hypercall、DM/HSM。

## 验证（Quality Loop 关闭条件）

H-176 关闭条件：**待验 commit 上有该场景的 QEMU 正向输出，且反向（关掉 VA/IPA 修复）会失败。**

- 正向：`make test-qemu-mmio-isv0-mmu` 的 expect 全 PASS，guest 以 `svm_done(0)` 结束。
- 反向（受控红，仿 `pause_fault`）：临时把 `mmio_handle_insn` 的 dispatch 从 IPA 改回 VA
  （或在 `guest_insn_fetch` 临时破坏翻译），用例必须失败；复原后回归 green。
- 回归：`make test` / `make test-linux` 保持 green（新增场景并入 `test` 聚合）。

## 风险与已知缺口

- 页表配置错误会让 guest 在开 MMU 后立刻卡死或产生 spurious fault（fail-closed 或误报），
  expect 里要有一行“MMU 已开”的显式观察，把“MMU 开失败”与“ISV=0 路径失败”区分开。
- `AT S12E1R` 走表要读 guest 的 Stage-1 表（在 `.bss`，PA `0x40200000+`），该区间已被 EL2
  恒等映射，不需要新 EL2 映射。
- 本片只证明 ISV=0 非恒等取指的 Stage-1 正路径；`L1[2]` 执行页观察、guest Stage-1 跨页/跨
  Device-RAM 边界的 pair 仍不在本片。
