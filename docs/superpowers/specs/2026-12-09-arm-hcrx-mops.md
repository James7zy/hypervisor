# ARM：guest 的 FEAT_MOPS 需要 HCRX_EL2.MSCEn

> 2026-12-09。**来源**：FWB 一片（HV-013，Jira HV-274）的关卡② 在 `-cpu max` 上跑 `make test-linux` 时发现的缺陷，单独立 Jira 票 HV-289 跟踪。
> **风险**：R2（每个 pCPU 的 EL2 控制寄存器；写错会让 guest 的指令 UNDEFINED 或放开未虚拟化的特性）。
> **时间盒**：半个工作日。**状态**：已完成；关卡② changes requested 只涉及 spec 与注释，已处理，见「关卡②」。

## 现象与根因

`-cpu max` 上两个 Linux guest 都启动到 `Run /init`，随即 `Kernel panic - not syncing: Attempted to kill init! exitcode=0x00000004`
（SIGILL，调用链 `el0_undef`）。基线 develop `51f1f31`（未含 FWB）上同样复现。

- guest 内核报告 “CPU features: detected: Memory Copy and Memory Set instructions”：`ID_AA64ISAR2_EL1.MOPS`（[19:16]）经
  `id_filter` 原样转发给 guest。
- initramfs 的 busybox 是静态 glibc，`objdump` 可见 `cpyfp/cpyfm/cpyfe`、`cpyp` 等：glibc 按 `HWCAP2_MOPS` 选用 MOPS 版 memcpy。
- FEAT_MOPS 在 EL1/EL0 受 `HCRX_EL2.MSCEn` 控制，为 0 时这些指令 UNDEFINED。hypervisor 从不写 `HCRX_EL2`；QEMU 复位为 0
  （真机复位值 UNKNOWN）。
- cortex-a72（默认 CPU）与 RK3588 的 A76/A55 都没有 FEAT_MOPS 和 FEAT_HCX，所以至今没暴露。

## 决定（架构师裁定）

**每个 pCPU 在 EL2 初始化时完整写 `HCRX_EL2`**（有 FEAT_HCX，即 `ID_AA64MMFR1_EL1.HCX[43:40]` 非 0 时）：值为 `MSCEn`，其余位 0。
与 `MDCR_EL2_INIT()` / `CPTR_EL2_INIT` 同一模式（`sysreg.h` 的宏，`cpu.c` 与 `secondary.c` 各调一次）。所有 VM 同值，不需要按 vCPU 切换。

放弃的做法：
- 在 `id_filter` 里对 guest 隐藏 MOPS：能修好 SIGILL，但 MOPS 指令本身不需要 EL2 保存或模拟，隐藏只会让 guest 少一个特性；
  KVM 的做法也是置 MSCEn。
- 置 `MCE2`：KVM 置 MCE2，并在 EL2 处理 MOPS 的“选项不一致”异常（EC 0x27，把寄存器与 PC 退回 prologue，`kvm_hyp_handle_mops`），
  因为 guest 在 EL1 执行 MOPS 时假定自己不会换核，未必能处理这个异常。本工程不置：vCPU 的 pCPU 亲和性静态，不会在 pCPU 之间迁移
  （`sched.c`；`hc_vm_set_affinity` 只对 CREATED 的 VM 生效），所以 vCPU 看到的 MOPS 选项不会变，这个异常不会发生；置了还需要一个
  不存在的 EC 0x27 处理函数。**触发条件**：一旦允许 vCPU 迁移，置 MCE2 并照 KVM 补处理函数（`sysreg.h` 的 `ponytail:` 注释）。

其余 HCRX 位保持 0：对应特性要么被 `id_filter` 隐藏（TCR2、SCTLR2），要么 QEMU 9.2 / 目标核没有（LS64、GCS、FPMR 等），要么 0 就是
“不陷入、不改变行为”的值（`-cpu max` 报告的 FEAT_NMI：TALLINT / VINMI / VFNMI 为 0 即不陷入、无虚拟超优先级；FEAT_CMOW：CMOW 为 0
即保持旧的 CMO 权限规则）。

> 2026-12-28 补：QEMU 11.1.4 的 `-cpu max` 已有 FPMR，而 `id_filter` 没有隐藏它，Linux 因此 panic；FEAT_D128 也没有隐藏。两者和 FEAT_NMI 现在都已隐藏，见 [ID 白名单](2026-12-28-id-hidden-features.md)。HCRX_EL2 仍只置 MSCEn。

### 设计模式对照

沿用“每 pCPU 写完整已知值”的 EL2 控制寄存器初始化（MDCR/CPTR），不引入新结构。

## 验收

- `make test-qemu-mops`（进 `make test`，第 44 个场景）：SVM guest 在 `-cpu max` 上读到 ID 里的 MOPS，在 EL1 执行一次
  CPYF 三段式拷贝和一次 SET 三段式填充，打印结果。去掉两处 `HCRX_EL2_INIT()` 的变异应失败（guest 进未安装的向量）。
- `-cpu max` 上 `make test-linux` 到 shell（本片证据，不进门禁）：VM1、VM2 跑在副 pCPU 上，覆盖 `secondary.c` 那一处写入；
  `test-qemu-mops` 只在 pCPU0 上跑，单独去掉副核那处调用的回归 `make test` 抓不到（已知缺口）。
- 门禁：`make host-test`、`make test`、`make test-linux`、x86 SVM / VMX。

## 不做

有 FEAT_MOPS 却没有 FEAT_HCX 的核（评审按架构版本判断不存在：MOPS 自 Armv8.7 起，而 8.7 起 HCX 必选；未逐字核对 ARM ARM）；
真机上 EL3 固件须置 `SCR_EL3.HXEn`，否则写 `HCRX_EL2` 陷入 EL3（Linux `booting.rst` 同样要求；RK3588 没有 HCX，板级移植新核时核对）；
其余新特性在 `-cpu max` 上的全面排查（本片只修 Linux 门禁暴露的这一处）；真机验证。

## 关卡②

独立评审（只读 subagent，REVIEW.md，R2）认为代码正确，changes requested 只针对决策记录：
1. major：spec 对不置 MCE2 的理由写反了（KVM 置 MCE2 并在 EL2 处理）→ 改为“静态亲和性、无迁移”的真实理由与触发条件，`sysreg.h` 加 `ponytail:`。
2. minor：注释与 spec 说“其余位对应的特性都被隐藏或不存在”不准（`-cpu max` 有 FEAT_NMI、FEAT_CMOW）→ 改为“或 0 即不陷入”。
3. minor：门禁没覆盖 `secondary.c` 的调用 → 记为已知缺口（`-cpu max` 上的 Linux 运行覆盖）。
4. minor：无参的函数式宏（ACRN C-PP-02）→ 保持，与同文件 `MDCR_EL2_INIT()` 一致；改成 `static inline` 时两者一起改。
5. info：真机需 `SCR_EL3.HXEn` → 记入「不做」。

