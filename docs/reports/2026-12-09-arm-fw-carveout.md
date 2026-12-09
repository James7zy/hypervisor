# 切片报告：ARM 固件保留内存（carveout）的 Stage-2 保护

> 2026-12-09。来源：路线图 HV-014（Jira HV-131，原 Linear H-122）“安全内存 carveout 的 Stage-2 保护”。
> 设计见 [spec](../superpowers/specs/2026-12-09-arm-fw-carveout.md)，用法与排查见 [devlog](../devlog/2026-12-09-arm-fw-carveout.md)。
> 上一片：[set/way 陷入](2026-12-09-arm-setway-trap.md)。

## 选题（架构师裁定）

set/way 一片之后，剩下的 ARM 票原先统一判为“等 RK3588”。逐条复核后改判 HV-014：票里的“TF-A 协商接口”在真机上就是
主机 DT 的 `/reserved-memory`，由板级移植时写进板级配置；Stage-2 侧的保护与固件无关，用假定的 carveout 就能在 QEMU 上验收。
其余（HV-020 GICv4 待查真机 GIC、OP-TEE 中介的验收在 RK3588 上、FWB 需要 FEAT_S2FWB）维持原判，见 spec 选题表。

## 提交

| commit | 内容 |
|---|---|
| `0010567` | `[arch_virt][feat] stage2`：板级 `BOARD_FW_CARVEOUT`（qemu_virt 为空）；`mmu/fw_carveout.h` 的 `fw_carveout_hit`；`stage2_build` 与自检拒绝碰到 carveout 的静态 RAM、设备窗口、Service VM 的 peer 窗口；`stage2_region_op(MAP)` 运行时兜底 |
| `8bf9a32` | `[tests][test] stage2`：host 变体 `stage2_build_carveout_test`（区间边界、VM1 在任何映射前被拒、手工建表后自检仍拒、安全 UART 页上的设备窗口被拒、peer 窗口被拒；svm 变体里同一 peer 窗口通过作对照）；`svm_carveout` 配置与 `make test-qemu-carveout`；`make test` 增至 42 个 QEMU 场景 |
| 文档提交 | spec、本报告、devlog、`current-architecture.md`、`CLAUDE.md`（场景数） |

## 验证

全部在 head `8bf9a32`（关卡② 修复之后）上，逐个串行运行（同一时刻只有一个 QEMU）：

| gate | 结果 |
|---|---|
| `make host-test` | rc=0；`stage2_build` 三个变体 linux 18439 / svm 15064 / carveout 26 条断言全过 |
| `make test` | rc=0，48 组 `ALL PASS`（含 `test-qemu-carveout`） |
| `make test-linux` | rc=0，`Linux XVM PASS` |
| `make test-x86`（SVM） | rc=0，11 个场景 PASS |
| `make X86=vmx test-x86`（KVM） | rc=0，11 个场景 PASS |

`test-qemu-carveout`：期望 `[hv] stage2: VMID 2 maps firmware-reserved memory`、`VM1 arch init failed; VM left OFF`、VM0 的
`SVM HVC: done`，禁止 VM1 的 `SVM: hello from VM1`。对照：同一场景换成不带 carveout 的 `svm_xvm2` 配置，VM1 打印 hello、两条拒绝行都没有，
说明场景确实区分得出来。变异测试：去掉 peer 检查、去掉自检里的检查，host 测试都会失败。

时间盒：1 个工作日，当天完成，未超。度量：关卡② 一轮 approve（5 条 minor，修复 squash 进对应提交后门禁首次即通过）。

## 架构师评审（关卡②）

独立评审（只读 subagent，REVIEW.md，风险 R2；评审认为按 Stage-2 隔离也可算 R3，故真机验证记为已知缺口）。逐条列出所有写 Stage-2 叶子的路径
（建表三处、`HC_VM_MEM_REGION`、平台设备分配、PCI BAR、s2perm 测试夹具、SMMU 跟随 Stage-2）并确认都被覆盖。**approve**，5 条 minor：

1. 自检拒绝 carveout 的断言原先跑在空表上，证明不了什么 → 改为手工建出与 `stage2_build` 逐叶相同的表再断言，变异测试确认。
2. `peer_config` 对 peer 调 `fw_clear`，连未校验的 peer 设备窗口也查了 → 只查 peer 的 RAM。
3. 被拒的 VM 是 Service VM 的 peer 时，Service VM 也被拒 → 写进 spec D2、架构文档与提交信息（与现有 peer 规则一致）。
4. 启动镜像复制在建表之前读写 VM 的 RAM，板级 carveout 写错时 EL2 可能在真机 TZASC 上 abort → 记入「不做」与已知缺口。
5. 运行时兜底没有测试 → 记入已知缺口。

## 已知缺口

- **运行时兜底未测**：`stage2_region_op(MAP)` 的拒绝只有一个分支、复用已测的判定函数，但 host 与 QEMU 都走不到它。
- **启动镜像复制**：`vm.c` 在建表前读 `ram_pa + boot_off`、写 `boot_copy_pa`，不查 carveout；板级移植时核对。
- **hypervisor 自身**：镜像与页池不在 carveout 里由板级链接脚本保证，没有检查。
- **不解析主机 DT**：板级手抄 `/reserved-memory`，与现有静态配置做法一致。
- **真机**：RK3588 上 BL31 / OP-TEE 区与 TZASC 的行为未验证。

## Jira 同步

合入 develop 后在 HV-131 评论提交、门禁结果与报告路径。Stage-2 保护在 QEMU 上能验收的部分已完成，票里的“与 TF-A 协商”在本工程的
静态配置模型里就是板级列表，所以 HV-131 改为 Done；RK3588 的实际区间与真机验证归 XL-007（HV-89）。

## 下一步

ARM 列剩下 HV-020 GICv4（HV-114，“先查真机 GIC，不支持就删票”）、OP-TEE 中介（HV-34）、FWB（HV-274）、XL-008/009。
GICv4 是否能先在 QEMU 的 TCG GICv4 上做，下一片开工前按票里的条件评估。
