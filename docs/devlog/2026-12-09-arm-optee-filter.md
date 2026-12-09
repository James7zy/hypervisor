# ARM OP-TEE 调用过滤（中介层第 1 片）

> 2026-12-09。结果见[切片报告](../reports/2026-12-09-arm-optee-filter.md)，设计见
> [spec](../superpowers/specs/2026-12-09-arm-optee-filter.md)。来源：路线图 HV-010/ARM-b（Jira HV-34）。

## 做了什么

- 新模块 `vmexit/optee_med.c` 的 `optee_mediate(x, vm_id, fwd)`：Service VM 的 Trusted App / Trusted OS 调用在 `smc_route` 判为
  FORWARD 之后先经它过滤，再由回调 `smc_forward` 发到 EL3。
- 白名单（照 Xen）：UID、版本、OS UUID / 版本、SHM 缓存开关转发，x1–x7 清零；`GET_SHM_CONFIG` 本地回 `ENOTAVAIL`；
  `EXCHANGE_CAPABILITIES` 双向过滤。其余拒绝，回 `NOT_SUPPORTED`。
- `handle_smc` 打印拒绝行，封顶 64 行。

## 怎么用

无需配置。板级 `BOARD_SMC_FIRMWARE` 为 1 时生效（qemu_virt 已是 1）。RK3588 移植时可以打开它：带内存的 OP-TEE 调用到不了 EL3。
回归：`make test-qemu-tee`；host：`build/host/optee_med_test`。

## 怎么排查

- `[hv] optee: VM<n> call 0x... refused`：该号不在白名单。`0x32000004`（`CALL_WITH_ARG`）等带内存的调用要等下一片的翻译；
  别的号先查 OP-TEE 的 `optee_smc.h` 是否带地址参数，再决定要不要加进白名单（加之前补 host 测试的穷举期望）。
- Service VM 的 Linux 报 “api uid mismatch”：OP-TEE 开了虚拟化（`CFG_NS_VIRTUALIZATION`），hypervisor 还没发 `VM_CREATED`，
  OP-TEE 对所有调用回 `ENOTAVAIL`。属下一片。
- `further refusals not logged`：已打满 64 行，后面的拒绝不再打印（仍然拒绝）。

## 为什么这样做

- OP-TEE 的参数是物理地址，原样转发等于让 Service VM 指挥 OP-TEE 读写任意非安全内存；先堵住，再做翻译。
- 白名单而非黑名单：未知的号默认到不了 EL3。
- 转发动作做成回调，模块不含汇编，能在 host 上把全部功能号穷举一遍。

## 已知缺口

不能开 TEE 会话（带内存调用未翻译）；不发 `VM_CREATED` / `VM_DESTROYED`；没在真实 OP-TEE 上跑过。见切片报告。
