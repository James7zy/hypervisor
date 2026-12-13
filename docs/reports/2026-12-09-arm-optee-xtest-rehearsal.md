# 演练报告：Linux Service VM 经中介层跑 OP-TEE `xtest`（QEMU）

> 2026-12-09。来源：路线图 HV-010/ARM-b（Jira HV-34）的验收项“`xtest` 基础用例通过”。RK3588 实机验收要等串口权限，
> 本演练在本机 QEMU 上先跑一遍，代码不变（develop `6c4e76a`）。

## 环境

| 部件 | 内容 |
|---|---|
| 固件 | TF-A v2.12 + OP-TEE 4.4.0（`CFG_NS_VIRTUALIZATION=y`，`CFG_VIRT_GUEST_COUNT=4`，`CFG_TZDRAM_SIZE=0xf00000`，2 个线程），QEMU `virt,secure=on,virtualization=on,gic-version=3` |
| hypervisor | develop 的 `HV_GUEST=linux` 构建（双 Linux VM），未改代码 |
| Service VM | Linux 6.12.103：门禁内核配置加 `CONFIG_TEE` / `CONFIG_OPTEE`（另建输出目录，门禁镜像不动）；guest DTB 加 `firmware/optee`（`linaro,optee-tz`，`method = "smc"`） |
| 用户态 | 门禁 busybox rootfs + optee_client 4.4.0 的 `tee-supplicant`、optee_test 4.4.0 的 `xtest` 与 20 个测试 TA、OP-TEE 自带的 4 个 TA（pkcs11 等），glibc 运行库 |
| 运行 | Service VM 的 `/init` 启动 `tee-supplicant` 后跑 `xtest -l 0`；VM1 同镜像但无 optee 节点 |

## 结果

Linux 的 OP-TEE 驱动经中介层完成探测（`optee: revision 4.4`、`dynamic shared memory is enabled`、`initialized driver`），
VM1 不探测。`xtest -l 0`：**138 个用例 134 个通过，38888 个子项 5 个失败**。通过的包括 1xxx 基本功能（TA 从 REE FS 加载、
RPC 共享内存、会话与取消）、2xxx socket、4xxx 加密、5xxx/6xxx 安全存储（经 supplicant 的 REE FS）、7xxx/8xxx、全部 pkcs11。

| 失败 | 原因 | 与中介层的关系 |
|---|---|---|
| 1006（os_test 命令 5）、1008.2、1016 | `TEE_ERROR_OUT_OF_MEMORY`：安全世界日志里对应的是 ldelf `populate_segments` → `sys_map_zi` 失败（共 76 次），即 OP-TEE 给该 guest 分区的 TA 内存不够。NS 虚拟化下每个 guest 的 TA RAM 是 TA 池 ÷ `CFG_VIRT_GUEST_COUNT` 再减去分区自己的核心数据与页表（`virtualization.c` `get_ta_ram_size`），15 MB TZDRAM 分 4 份后同时开两个 TA 或大 TA 就不够 | 无关：`sys_map_zi` 不走 RPC，安全日志里没有任何 RPC 分配或共享内存失败 |
| 1033 | 打不开 `supp_plugin` 测试 TA（`ITEM_NOT_FOUND`）：需要 tee-supplicant 插件 `.so`，optee_test 的 make 构建不产出 | 无关：演练环境未装插件 |

第一轮（未装 OP-TEE 自带 TA、未起 `lo`）另有 pkcs11 全部 `CKR_DEVICE_ERROR`（找不到 pkcs11 TA）与 2001–2004 socket
`COMMUNICATION`（无回环口），补齐环境后第二轮全部通过。

其余安全日志中的 TA panic、用户态 abort、签名长度错误是 xtest 有意构造的负例，测试本身判为通过。

Linux 探测时发的 `GET_THREAD_COUNT`（`0xb200000f`）被中介层拒绝（不在白名单），驱动按默认值继续，无影响；保持拒绝。（2026-12-12 改为转发并截断：拒绝会让 Linux 的 system session 不可用，见 [spec](../superpowers/specs/2026-12-12-arm-optee-thread-count.md)。）

## 结论与后续

- 中介层（2a–2c）在真实 Linux 驱动 + tee-supplicant 下工作：会话、取消、RPC 共享内存、REE FS 加载 TA 与安全存储都走通。
- 4 个失败都可归因于 OP-TEE 构建配置或演练环境，不是中介层。要在 QEMU 上全绿：OP-TEE 以 `CFG_VIRT_GUEST_COUNT=2`
  （或加大 TZDRAM）重建，并装 supplicant 插件——留待需要时做。
- HV-34 的验收仍要在 RK3588 + 厂商 TF-A/OP-TEE 上复跑；本演练的镜像与步骤可直接搬过去（厂商 OP-TEE 需开启 NS 虚拟化，
  否则 2a 的 `VM_CREATED` 登记会失败）。

日志：本机 `hv-artifacts/optee/evidence-xtest-ns.log`（正常世界）、`evidence-xtest-secure.log`（安全世界）。
