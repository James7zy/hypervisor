# ARM PSCI：FEATURES 报告 CPU_ON，SYSTEM_RESET2 只认 WARM

## 背景与决定

PSCI SMC32 参数截断那一片的关卡② 评审（[smc32-args](2026-12-12-arm-psci-smc32-args.md)）顺带指出两处与 PSCI 1.1
（DEN0022）不符，KVM（linux-6.12 `arch/arm64/kvm/psci.c`）的做法可作对照：

- `PSCI_FEATURES` 的表里没有 `CPU_ON_32` / `CPU_ON_64`，问它们会答 NOT_SUPPORTED，可 CPU_ON 早就实现了。
  KVM 对两者都答 0。
- `SYSTEM_RESET2` 接受 reset_type 1，当成「冷复位」去复位 VM。PSCI 1.1 的架构复位类型只定义了
  0（SYSTEM_WARM_RESET）；1..0x7FFFFFFF 保留；bit 31 置位是厂商类型。冷复位由 `SYSTEM_RESET` 负责，
  没有对应的 reset_type。[10-28 的 PSCI 设计](2026-10-28-m11-pre-b-psci-smccc-design.md)把 1 写成 cold 是误读。

Linux 只用 reset_type 0（`psci_sys_reset`），也不问 CPU_ON 的 FEATURES，所以门禁一直没碰到。别的 guest 按规范
探测或传保留值时会出错。

决定（2026-12-12）：两处都按 PSCI 1.1 改。

- FEATURES 表补上 `CPU_ON_32` 和 `CPU_ON_64`。
- `SYSTEM_RESET2` 只接受 reset_type 0，其余一律 INVALID_PARAMETERS，VM 继续运行。我们不实现厂商复位类型，
  KVM 则把厂商类型交给用户态，两者不同；规范允许对不支持的类型答 INVALID_PARAMETERS。

时间盒：半天。属于 epic HV-3。

## 设计

`psci_features` 的 switch 加两个 case；`SYSTEM_RESET2` 的判断从 `x1 > 1` 改成 `(u32)x1 != 0`：
reset_type 在 SMC32、SMC64 两种形式里都是 uint32（DEN0022 5.1.11），TF-A 和 KVM 也只读低 32 位，
所以 SMC64 调用的 x1 高位杂值不影响判断（旧代码会把它拒掉）。
SMC32 版本的 x1 已在 `psci_handle` 入口截成 32 位，所以 `SYSTEM_RESET2_32` 的高位杂值不影响判断。

设计模式：不引入新结构，沿用 `psci_features` 现有的查表 switch。

## 验证

psci 场景新增两项检查：

- `FEATURES(CPU_ON_32)` 和 `FEATURES(CPU_ON_64)` 都答 0；
- `SYSTEM_RESET2_64(1)` 和 `SYSTEM_RESET2_32(0x80000000)` 都答 -2，VM 没有复位，后面的检查照常打印。

`make test-qemu-psci` PASS。变异：

- 去掉 FEATURES 表里的 CPU_ON → `FEATURES(CPU_ON) == 0` 缺失，FAIL；
- 判断改回 `x1 > 1` → reset_type 1 复位了 VM，从 `SYSTEM_RESET2(reserved, vendor)` 起 26 行缺失，FAIL。

接受一侧 psci 场景测不了（会复位自己），Linux 默认冷复位、走 `SYSTEM_RESET`，所以原先没有场景让
`SYSTEM_RESET2(0)` 真的复位 VM，「一律拒绝」的变异能通过所有门禁。现由 lifecycle 场景覆盖：VM1 第 3 次
启动改用 `SYSTEM_RESET2_64(0)` 请求复位，Service VM 必须在 lifeline 上看到第 2 个事件，且类型是 guest
复位（2）。`test-qemu-lifecycle`、`test-qemu-lifecycle-xvm2` PASS。变异：

- 一律拒绝 → `SYSTEM_RESET2 - stopping all vCPUs`、`lifeline seq=2` 和结尾的 `done (x1=0x0)` 缺失，FAIL；
- 复位报成 guest 关机事件（`VM_LIFELINE_GUEST_OFF`）→ 结尾 `done (x1=0x0)` 缺失，FAIL。

## 不做

- 厂商复位类型（bit 31）：没有需求，继续答 INVALID_PARAMETERS。
- `SYSTEM_SUSPEND`、`PSCI_FEATURES` 对 CPU_SUSPEND 的 flags 位（扩展 StateID 格式）：现状保持。
