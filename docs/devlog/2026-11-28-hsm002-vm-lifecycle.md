# HSM-002a：VM query/pause/resume ioctl

> 2026-11-28。实现 `53256d9`，测试 `d9cfb88`。报告见
> [切片报告](../reports/2026-11-28-hsm002-vm-lifecycle.md)，设计见
> [spec](../superpowers/specs/2026-11-28-hsm002-vm-lifecycle-design.md)。
> HSM-001 的骨架见 [devlog](2026-11-28-hsm001-module.md)。

## 它做什么

在 `/dev/acrn_hsm` 上增加静态模型能支持的 VM 生命周期 ioctl：

| ioctl | 参数 | hypercall | 说明 |
|---|---|---|---|
| `HV_HSM_IOCTL_VM_QUERY` | `struct hv_hsm_vm_query` | `HC_VM_QUERY` | 返回状态字 |
| `HV_HSM_IOCTL_VM_PAUSE` | `unsigned int vmid` | `HC_VM_PAUSE` | Service-only |
| `HV_HSM_IOCTL_VM_RESUME` | `unsigned int vmid` | `HC_VM_RESUME` | Service-only |

状态字：vmid[15:0]、service[16]、online[31:17]、paused[32]、exec_quiesced[33]。

## 错误映射

`HC_OK=0`、`HC_EINVAL=-1`、`HC_EPERM=-2`、`HC_ENOSYS=-3`、`HC_ENODEV=-4`、
`HC_EBUSY=-5` → 对应 Linux errno。

**注意**：HC 错误码以 64 位补码返回，`HC_EINVAL(-1)` 就是 `~0UL`；不要把 `~0UL`
当 SMCCC NOT_SUPPORTED 哨兵，否则 pause self 会变成 `ENOSYS`。未知 vendor id 由
`hypercall_dispatch` 返回 `HC_ENOSYS(-3)`。

身份/角色先于参数：`HC_VM_PAUSE` 的表项是 `HC_ROLE_SERVICE`，非 Service VM 的
pause（即使是非法 vmid）先得到 `EPERM`；Service VM 对自身 pause 得到 `EINVAL`。

## 测试

`hsm_test <vm>`（gate 聚焦后运行）：

- VM0：version → query self → query peer → pause peer / PAUSED / 重复 pause EBUSY /
  resume / 重复 resume EBUSY / pause self EINVAL → `negative ok`。
- VM1：version → query self → pause peer EPERM → `negative ok`。
- 共同负路径：`flags!=0` → `EINVAL`；query vmid 2 → `ENODEV`；pause vmid 2 在
  VM0 → `ENODEV`、在 VM1 → `EPERM`；未知 ioctl → `ENOTTY`。

gate 对每个 VM 的输出块做精确匹配（见报告）。

## 构建与 gate

```sh
export PATH=/home/corsair/Music/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-aarch64-none-linux-gnu/bin:$PATH
make hsm HSM_KERNEL_DIR=/home/corsair/Music/virtual/linux-6.12.103
# 替换 initramfs 中的 hsm.ko/hsm_test，更新 tests/linux-gate.sha256 第 2 行
make test-linux
```

## 已知限制

- 静态模型没有 create/destroy/start/reset；H-110 保持 In Progress。
- pause 后只查 PAUSED 位，不等 quiesced；gate 之后对 VM1 的聚焦隐含验证 resume。
- UAPI 的 HC 常量需与 `hypercall.h` 人工同步。
