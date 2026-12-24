# Guest 与测试目录迁移验收

[决策](../adr/0046-guest-test-layout.md) · [范围](../superpowers/specs/2026-12-22-guest-test-layout.md) · [步骤](../superpowers/plans/2026-12-22-guest-test-layout.md)

## 路径切换

| 原位置 | 新位置 |
|---|---|
| `guest/hsm/hsm_test.c` | `tests/guest/hsm_test/hsm_test.c`，仍引用 `guest/hsm/hsm_uapi.h` |
| `guest/` 下 11 个测试驱动及工具目录 | `tests/guest/` 下的同名目录 |
| `guest/` 下两个 DTS 和 ARM64 Linux 配置 | `guest/arm64/` |
| `tests/irqinj/`、`tests/vspi/` | `tests/arm64/` 下的同名目录 |
| `tests/check_*` | `tests/checks/` |
| `tests/run_*`、`tests/vmx_controller_test.py`、两个镜像校验清单 | `tests/integration/` |

`guest/hsm/` 的驱动与头文件、`guest/initramfs-init.sh` 不搬。x86 的配置片段只服务于验收镜像，仍在 `tests/x86/linux/`。
常用 make 目标、镜像内路径与校验值不变。仓库外脚本若直接引用旧源码或测试路径，需按上表调整。

## 验收证据

- RED（`3eb689b5`）：`gcc -fsyntax-only -Iguest/hsm tests/guest/hsm_test/hsm_test.c` 和 `python3 -B tests/checks/check_s2perm_output_test.py` 均因目标文件不存在失败。复用现有检查，不新增路径清单测试。
- 第一步（`f7b556bd`）：18 个文件原样移动。独立工作树中 ARM64 `make hsm`、x86 镜像构建脚本的 5 个用户程序和 6 个外部模块均编译通过。`make test-linux` 与 `make test-x86-linux` 分别报告 `Linux XVM PASS`、`x86 Linux PASS`，四个镜像校验值不变。
- 第二步（`46637060`）：两板 DTB、`make hsm`、`make host-test`、4 个检查器自测、5 个运行脚本自测、VMX controller 的 28 个测试通过。
- `make test`：`ALL PASS`（56 组，退出码 0）；`make test-linux`：`Linux XVM PASS`；`make test-x86`：`x86 test: PASS sysoff.txt`，退出码 0。
- 首次并行验收的 x86 Linux 场景在 VM1 的 RES 中断计数处失败：`AssertionError: ((16, 51), (19, 95), 1)`，CPU1 增量 44，门限 45。脚本为 100% 重命名，未放宽门限。原命令复跑 `CPU1 RES 46 -> 98`、`x86 Linux PASS (SVM)`。

### 补充对照：x86 设备模型

`make X86_BUILD_DIR=build/layout-x86 test-x86-dm` 在 QEMU 11.1.4 的 SVM 后端两次失败。SR-IOV 前 `iommu_budget_ok` 发现 `dev 0x30 (VM2) read 0x0` 已累计 8 条 DMA 故障记录，无法再用日志证明后续没有拦截。未跳过检查。

独立检出迁移前 `3eb689b5`，同命令同镜像复现相同的 8 条记录和断言。两版 `hypervisor.bin` 哈希一致（SHA-256 前缀 `95ef75975bac4436`），ELF 的三个 `PT_LOAD` 段逐字节相同，差异在调试信息；DM 脚本与镜像校验清单也完全相同。该环境的失败在迁移前已存在，根因未定（2026-12-24 补：已定位。8 条记录是门禁自己的越界探针，两个 QEMU 版本都拦住了；失败的根因是 hypervisor 全局共用一份故障打印额度，已改为按请求者节流，见[报告](2026-12-24-iommu-fault-throttle.md)）。另用 QEMU 9.2.4 对照时，串口在 `GATE_61_END:0` 后断开（`BrokenPipeError`），没有到达该断言。

`make X86=vmx X86_BUILD_DIR=build/layout-vmx test-x86-dm` 报告 `x86 DM PASS`，覆盖同一入口至 SR-IOV 驱动轮，不代替 SVM 结果。

## 审查与边界

R1。独立审查 `3eb689b5..46637060` 未发现阻塞项。采纳一条文档意见：保留旧评估基线记录的当时路径，更新当前的用例说明。`git merge-tree` 预演：`feature/x86-hlt-block` 可自动合并；`feature/small-image` 在基线已有 5 个冲突，迁移未新增冲突文件。

裁定：目录迁移可合入。规定的 `test`、`test-linux`、`host-test` 以及路径专项构建与检查均通过；SVM DM 补充场景有独立基线反例和加载段对照，属既有问题，不宣称该场景通过，不在路径迁移中修改 IOMMU 或测试判断。后续应单独定位该版本 QEMU 上 DMA 记录的来源。

试行记录：新派 6 次，约 48 分钟；独立审查发现 1 处历史文档误改，独立验收见上述 2 项失败。各代理 token 和上下文压缩未采集。未重建或覆盖共享镜像，未验证 RK3588 实板及 VMX 全场景。Jira MCP 不可用，未同步。
