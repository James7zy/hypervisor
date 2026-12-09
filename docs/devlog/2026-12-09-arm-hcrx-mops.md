# ARM：guest 的 FEAT_MOPS 与 HCRX_EL2

> 2026-12-09。结果见[切片报告](../reports/2026-12-09-arm-hcrx-mops.md)，设计见
> [spec](../superpowers/specs/2026-12-09-arm-hcrx-mops.md)。Jira HV-289。

## 做了什么

- `sysreg.h` 的 `HCRX_EL2_INIT()`：有 FEAT_HCX（`ID_AA64MMFR1_EL1.HCX`）时把 `HCRX_EL2` 完整写成 `MSCEn`。
- `cpu_arch_init`（启动核）与 `secondary_main`（副核）各调一次，紧跟 `MDCR_EL2_INIT()`。
- `make test-qemu-mops`：SVM guest 在 `-cpu max` 上执行 CPYF 与 SET 三段式指令。

## 怎么用

无需配置。在 QEMU 上用较新的 CPU 跑 Linux 门禁，要改 make 变量 `LINUX_QEMU_ARGS`，**不是**环境变量 `QEMU_EXTRA_ARGS`
（`LINUX_GATE_ENV` 会覆盖后者）：

```sh
make test-linux LINUX_QEMU_ARGS='-machine iommu=smmuv3,highmem-ecam=off -device edu,addr=2,dma_mask=0xffffffff \
  -device pcie-root-port,id=rp4,addr=4,chassis=4 -device e1000e,bus=rp4,romfile= -cpu max,sve=off,sme=off'
```

确认真的换了 CPU：`/tmp/linux-xvm.log` 里应有 `CPU features: detected: Memory Copy and Memory Set instructions`。

## 怎么排查

- guest 在 `/init` 处 `Kernel panic ... exitcode=0x00000004`、调用链 `el0_undef`：EL0 执行了 EL2 没放开的指令。先看 guest 报告检测到了
  哪些 CPU 特性，再查 `id_filter` 是否转发了它、对应的 EL2 使能位（HCRX、CPTR 等）是否设了。
- SVM guest 打印前就 `s2 fault ... ipa=0x200`：guest 在 EL1 走进未安装的同步异常向量（VBAR 0），多半是 UNDEFINED 指令。

## 为什么这样做

- MOPS 指令不需要 EL2 保存或模拟，放开比隐藏好（与 KVM 一致）。
- 不置 MCE2：vCPU 不会在 pCPU 之间迁移，MOPS 的“选项不一致”异常不会发生；允许迁移时要照 KVM 置 MCE2 并补 EC 0x27 处理。

## 已知缺口

`test-qemu-mops` 只覆盖启动核那处写入（副核由 `-cpu max` 上的 Linux 运行覆盖，不在门禁里）；真机 EL3 须置 `SCR_EL3.HXEn`；
其余新特性在 `-cpu max` 上未全面排查。
