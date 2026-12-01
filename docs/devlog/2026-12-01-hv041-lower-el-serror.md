# HV-041：lower-EL SError 只 park vCPU

> 2026-12-01。设计见 [spec](../superpowers/specs/2026-12-01-hv041-lower-el-serror-design.md)，
> 结果见[切片报告](../reports/2026-12-01-hv041-lower-el-serror.md)。

## 做了什么

- `vectors.S`：lower-EL AArch64 SError 槽位与 4 个 AArch32 槽位改为 `lower_el_park_entry`，
  取 ESR/ELR 后进 C 的 `handle_lower_park()`：计数、打印、park 当前 vCPU。
- 统计新增 `VCPU_EXIT_SERROR`（EC 0x2F），shell `stats` 新增 `SERR` 列。
- 测试 profile `svm_serror`：EL2 钩子把测试 HVC `0x8700FFFE` 变成“ESR=SError + 跳到
  `hv_vectors + 0x580`”，场景 `test-qemu-serror` 入 `make test`。

## 为什么这样做

- `HCR_EL2.AMO = 1` 让 guest 的 SError 进 EL2；原槽位直接 panic，一个 guest 停掉整颗 pCPU。
- park 是 ADR-0007 已有的 vCPU 级 fail-stop，不需要新机制；不保存 guest 帧，CPU_ON 会重建。
- QEMU 不产生物理 SError，只能从 EL2 侧注入；跳向量地址本身才能验证接线。
- VM1 等到 +300 ms 才打印：10 ms 时间片下早打印的横幅证明不了 pCPU 在 SError 后还活着。

## 用法

`hv> stats` 的 `SERR` 列是该 vCPU 收到的 lower-EL SError 次数；被 park 的 vCPU 可由 PSCI
CPU_ON 重新拉起。已知限制：异步 SError 记在当时运行的 vCPU 头上（见 spec「不做」）。
