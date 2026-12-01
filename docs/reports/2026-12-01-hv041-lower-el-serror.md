# HV-041：guest SError 只停 vCPU —— 切片报告

> 日期：2026-12-01。Linear [H-202](https://linear.app/jamestam/issue/H-202)。批次
> HV-Isolation-MultiArch（时间盒至 2026-12-21）。设计见
> [spec](../superpowers/specs/2026-12-01-hv041-lower-el-serror-design.md)，用法与原理见
> [devlog](../devlog/2026-12-01-hv041-lower-el-serror.md)。

## 交付

| commit | 内容 |
|---|---|
| `60d0365` | `svm_serror` profile + EL2 注入钩子；`test-qemu-serror`（VM0 SError，同 pCPU 的 VM1 于 +300 ms 打印）；统计测试与 shell header 检查 |
| `3dbab4b` | SError / AArch32 槽位 → `lower_el_park_entry` → `handle_lower_park`（计数、打印、park）；`SERR` 统计列 |

## 验证

- RED（`60d0365`，旧向量表）：`FAIL: forbidden '!VEC' found`（`!VEC ESR=0xbe000000`），
  VM1 的 +300 ms 行与 done 都缺失：pCPU0 卡死。
- GREEN：
  - `3687e6e`（与最终 `3dbab4b` 只差一段注释）：`make host-test` 全过；`make test` rc=0、30 组
    `ALL PASS`（含 `test-qemu-serror` 与 shell 的 `... OTHER SERR MMIO ...` header；
    `pause_fault` 受控红照旧）；`make test-linux`：`Linux XVM PASS`。
  - `3dbab4b`：`make test-qemu-serror` 复跑 ALL PASS（加注释后的确认）。
- 场景关键行：`[hv] lower-EL exception: vm=0 vcpu=0 pcpu=0 ec=0x2f esr=0xbe000000 ... serror=1: vCPU parked`、
  `SVM: serror vm1 ran after the SError`。

## 关卡② 评审

独立评审 **PASS**。已核对：入口栈与 DAIF 与 `el1_sync_handler` 相同，`hv_restore` 按
`g_hv_ctx` 重置 SP；该路径上 `current_vcpu()` 不为空；0x580 是 lower-EL AArch64 SError 槽位；
接错槽位或桶都会让期望失败。发现：

1. 重要（已知缺口，已写入 spec 并在代码留 `ponytail:` 注释）：EL2 从不解除 PSTATE.A，跨切换
   pending 的 SError 会落到下一个 guest；EL2 自身引起的 SError 也会被记到 guest。QEMU 不可触发，
   随 XL-007（H-175）。
2. 架构文档异常表过期（还写着未知 EC 走 `cpu_arch_halt`）：已更新。
3. 钩子跳 `hv_vectors` 符号而非读 `VBAR_EL2`：接受（`head.S` 只设一次 VBAR）。
4. 既有 `s2fault` 场景的 `hello from VM1` 在 10 ms 时间片下会早于 VM0 的 fault 打印，证明不了
   pCPU 存活：范围外，开后续票。

## 已知缺口

- 异步 SError 归属（见上 1）。
- AArch32 槽位无运行期测试（`HCR_EL2.RW = 1` 下不可达）。
- `s2fault` 场景证明力不足（后续票）。

## 度量

派发 subagent 1 次（关卡② 评审）；首次 gate 全绿；评审打回 0 次。
