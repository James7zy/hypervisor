# HSM-004a：VM 内存区间与 GPA→HPA —— 切片报告

> 日期：2026-11-29。分支 `feature/hsm007-io-req`，合入 `dev`。Linear
> [H-130](https://linear.app/jamestam/issue/H-130/hsm-004-内存管理接口)。
> 设计见 [spec](../superpowers/specs/2026-11-29-hsm004-memory-region-design.md)。

## 交付

- **hypercall**：`HC_VM_MEM_REGION`（MAP/UNMAP/PROTECT）与 `HC_VM_GPA2HPA`，
  module MEM=3，仅 Service VM；dispatch ABI 从 x1/x2 扩到 x1..x5。
- **Stage-2**：`s2_lookup` 表遍历；`stage2_region_op` 4 KB 粒度、全局锁、
  MAP 部分失败回滚；失效用临时 `VTTBR_EL2`（目标 VMID）+ `tlbi vmalls12e1is`
  广播后恢复。
- **HSM**：`hsm_hvc5`、`HV_HSM_IOCTL_MEM_REGION / GPA2HPA / MEM_CHECK`；
  MAP 前轮询 `EXEC_QUIESCED`（暂停只是请求）。2026-12-26 补：只对 STARTED 的目标轮询，CREATED 的直接交给 hypervisor；以前失败的 MAP 留下模块页，之后每次 MAP 都 EBUSY，现在什么也不留；`MEM_CHECK` 只读 `HV_HSM_MEM_IPA` 那一页，在 Service VM 里回 EPERM（[HSM 随机测试](../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)的 M2、H1）。
- **gate**：VM0 暂停 VM1 → 映射 pattern A → 恢复；VM1 读 A；VM0 换成 B；
  VM1 读 B（TLB 失效的 read-back 证明）；VM0 查 VM1 的 GPA→HPA；最后撤销。

## 关卡①复核的处置

复核指出的问题全部修入设计与实现：

1. MAP 的源地址改为**调用者 GPA**（EL2 自己翻译），不向 guest 暴露 HPA。
2. GPA2HPA 仅 Service VM（用户 VM 查自身也会泄漏 HPA）。
3. 目标必须 paused **且** `EXEC_QUIESCED`；否则 `HC_EBUSY`。
4. 失效用目标 VMID（`stage2_flush_vm()` 刷的是当前 VMID）。
5. 参数宽度：dispatch 扩到 x1..x5，ADR-0022 修订。
6. 全局 `s2_op_lock`（表池 bitmap 共享）。
7. 错误码：参数/overlap → `HC_EINVAL`；表池耗尽/回滚失败/未 quiesced → `HC_EBUSY`。
8. 目标不含自身（运行中的调用者无法 quiesced）。

ADR-0022、ADR-0025 各加 2026-11-29 修订。

## 验证

- `make host-test`：全绿（s2_table 121 断言含 lookup；hypercall 105 断言含
  新的 role/quiescence/self/error-class 用例）。
- `make test`：26 ALL PASS + 1 VSPI ALL PASS（唯一受控红仍是 pause_fault 负例）。
- Linux gate（含 mem-setup/check/swap/check/teardown）连续 **10/10 PASS**。

## 已知缺口

- **运行中目标的动态映射**：本片要求目标 paused+quiesced；跨 PE 的并发映射
  留给第一个 live 映射消费者（DM-004/XL-006）。
- **区间合并/注册表**：未做；映射直接落在表上，overlap 由 `s2_map` 拒绝。
  触发条件同上。
- 动态映射固定 4 KB 粒度（`stage2_region_op` 的 `ponytail:` 注释）。
- 未验证真机（RK3588）。
