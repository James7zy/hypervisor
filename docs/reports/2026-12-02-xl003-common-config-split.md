# XL-003/通用：VM 配置拆成通用核心与 `vm_config_arch` —— 切片报告

> 日期：2026-12-02。Linear [H-219](https://linear.app/jamestam/issue/H-219)（父票 XL-003 / H-124，批次 HV-Dynamic-VM）。
> 设计见 [spec](../superpowers/specs/2026-12-02-xl003-common-config-split-design.md)，原理见 [devlog](../devlog/2026-12-02-xl003-common-config-split.md)。

## 交付

| commit | 内容 |
|---|---|
| `89c4a27` | `stage2_build_test` 经 `.arch.vmid` 设置 VMID（重构切片的 RED：旧结构下编译失败） |
| `79886e5` | `<arch/vm_config.h>`（arm64、x86 桩）；`vm_config` 去掉 `vmid` / `bootinfo_ipa`、内嵌 `arch`；`vm_configs.c`、`stage2.c`、`stage2_build.c`、arm64 `guest/vm.c` 改读 `cfg->arch`；启动行移入 arm64 `vcpu_arch_reset`；x86 桩头注释写明 host 测试依赖 |

## 验证

- 提交前：`make host-test`、`make test-x86-stub`、arch 边界检查、`make test-qemu`（SVM 启动行不变）通过。
- 全量 gate 跑在 `ccfc704`（`build/test-*` 清空后从零构建）：`make host-test` 全绿；`make test` 30 个 ALL PASS + arch boundary PASS，
  唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期；9 个 SVM 场景的 `SVM: launching VMID=` 期望行照常匹配）；
  `make test-linux` 连跑 3 次 `Linux XVM PASS`，日志里的启动行不变（`[hv] Linux guest: VMID=1 … dtb=0x42000000`、`VMID=2`）。
- 最终提交 `79886e5` 与 `ccfc704` 只差 x86 桩头的一段注释。

## 关卡②（`REVIEW.md`，按 R3：触及 VTTBR 的 VMID 与对端窗口的身份判断）

结论：无 blocking、无 major，批准；3 条 minor 全部处理：

1. `current-architecture.md` 的类图仍列 `vmid` / `bootinfo_ipa`。**已改**，并顺手修了早已过时的 `pcpu_base`。
2. arm64 的 `stage2_build` host 测试编译时用的是 x86 桩的 `<arch/vm_config.h>`，AMD-Core 改桩形状会让它编不过。
   **已在桩头注释写明**（编不过不会静默，不必现在改 Makefile）。
3. `arch-hook-contract.md` 没写 `vcpu_arch_reset` 负责打印启动行（SVM 期望文件与 Linux gate 依赖它）；spec 的初始化
   写法措辞。**已改**。

审查确认：通用代码不再读这两个字段（只有板级的 `vm_configs.c` 写）；`vcpu_arch_reset` 只有 `vm_init` 一个调用者，
启动行次数与顺序不变（PSCI CPU_ON / SYSTEM_RESET 不调它）；VMID 改成 u16 安全（配置值 1、2，VTCR 的 VS=0 即 8 位
VMID）；嵌套指定初始化互不覆盖；内嵌 arch 结构沿用既有接缝，不需要钩子；arch 边界检查通过。

## 已知缺口

- VMID 的运行期分配与回收（HV-045/通用）。
- vuart 的 PL011 地址仍在通用部分（DM-011）。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 0 次（3 minor 全修）；gate 修复 0 次；Linux gate 3/3。
