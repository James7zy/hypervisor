# ARM PSCI：SMC32 调用只取参数的低 32 位

日期：2026-12-12 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/vmexit/vpsci.c`、`arch/hypercall.h`、`tests/svm/cases/psci.c`

## 背景与决定

SMCCC 规定，功能号 bit 30 清零的 SMC32/HVC32 调用，参数是 W1..W7，寄存器高 32 位不属于调用方，被调方必须忽略
（KVM 的 `kvm_psci_narrow_to_32bit` 正是这样做的）。`psci_handle` 一直按 64 位用 x1..x3：
- `CPU_ON_32` 的目标亲和性高位有杂值时误报 `INVALID_PARAMETERS`，入口地址和 context id 带着高位进 vCPU；
- `AFFINITY_INFO_32` 同样误报 `-2`；
- `SYSTEM_RESET2_32` 的 reset_type 也按 64 位判。

arm64 Linux 用 64 位的 CPU_ON / AFFINITY_INFO / CPU_SUSPEND，所以门禁一直没碰到；用 32 位功能号、寄存器高位不干净的
guest（例如从 AArch32 习惯移植来的固件或测试程序）会被拒或跳错地址。

决定（2026-12-12）：在 `psci_handle` 入口，对所有 SMC32 PSCI 功能号把 x1..x3 就地截成 32 位（KVM 只截带参数的
那几个，并在返回时清零 x1..x3；其余 SMC32 PSCI 调用不读 x1..x3 或本来就按 32 位读，两种做法等价）。只在 PSCI 分发里做：
厂商 hypercall 区（0x86…）的功能号也是 SMC32 形式，但它们的 ABI 用 64 位参数，不能动。进展记在 epic HV-3。时间盒半天。

## 设计

- `arch/hypercall.h` 加 `SMCCC_SMC64`（bit 30）；`psci_handle` 开头 `(fn & SMCCC_SMC64) == 0` 时截断 x1..x3。
- 就地改 guest 的 x1..x3：SMCCC 下这些是结果寄存器，调用方不能指望它们保持原值（Linux 的 `arm_smccc_1_1_hvc` 也当作被改）。
- 设计模式：无新结构，就在已有的分发函数入口加一步。

## 验证

- `tests/svm/cases/psci.c`：
  - `AFFINITY_INFO_32` 的 x1、x2 高位全 1、低位为 0 → 必须答 ON（0）；同样的 x1 用 `AFFINITY_INFO_64` → 必须答 `-2`
    （64 位调用不截，Aff1 以上非零）；
  - vCPU1 的 re-ON 改用 `CPU_ON_32`，目标、入口、context id 的高位都放杂值；re-ON 入口先把 x0 存下，必须等于低 32 位 0x5EED。
- `make test-qemu-psci` PASS。变异：
  - 去掉截断 → `AFFINITY_INFO_32 ignores the upper halves`、re-ON 及其后各行缺失，FAIL；
  - 不分位宽一律截断 → `AFFINITY_INFO_64 keeps the upper halves` 缺失，FAIL。

## 不做

- `SYSTEM_RESET2_32` 会让 VM 重启，用例里不测；走的是同一处截断。
- `CPU_SUSPEND_32` 的参数本来就不用（保持上下文语义），不受影响。
- 厂商 hypercall（0x8600xxxx）也是 SMC32 功能号却用 64 位参数、返回 64 位 x1，偏离 SMCCC；两端都是我们自己的代码，
  今天不出问题，AArch32 调用方或按规范截断的中间层会出错。真修要换成 SMC64 功能号（0xC600xxxx），是 ABI 变更，不在本片。
- 原有的小缺口，本片不动：`PSCI_FEATURES` 没把 CPU_ON 报为支持；`SYSTEM_RESET2` 把 reset_type 1 当冷复位，
  PSCI 1.1 架构复位只定义了 0。两项都已由 [FEATURES / RESET2 一片](2026-12-12-arm-psci-features-reset2.md) 补上。
