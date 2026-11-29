# HSM-004a：内存区间与 GPA→HPA

> 2026-11-29。设计见 [spec](../superpowers/specs/2026-11-29-hsm004-memory-region-design.md)，
> 结果见[切片报告](../reports/2026-11-29-hsm004-memory-region.md)。

## 做了什么

- hypercall `HC_VM_MEM_REGION` / `HC_VM_GPA2HPA`（Service-only）；dispatch
  ABI 扩到 x1..x5。
- `s2_lookup` + `stage2_region_op`（4 KB、全局锁、失败回滚、目标 VMID 的
  IS TLBI）。
- HSM：`hsm_hvc5` 与三个 ioctl；MAP 前轮询 `EXEC_QUIESCED`。
- gate：map→读→swap→再读（TLB 失效证明）+ GPA→HPA 查询。

## 为什么这样做

- MAP 传**调用者 GPA**：EL2 自己翻译，用户态永不接触 PA（关卡①复核结论）。
- 目标必须 paused+quiesced：`vm_is_paused` 只是请求（ADR-0028）。
- 失效临时切 `VTTBR_EL2`：`vmalls12e1is` 是 VMID 作用域（ADR-0025）。

## 结果

`make host-test` 全绿；`make test` 27 组 ALL PASS（受控红 pause_fault 除外）；
Linux gate 10/10。

## 已知限制

运行中目标的映射、区间注册/合并、块粒度映射未做；触发条件见报告。
