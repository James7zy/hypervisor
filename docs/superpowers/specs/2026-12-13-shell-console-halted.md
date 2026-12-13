# EL2 shell：`vm_console` 拒绝已停机的 VM

日期：2026-12-13 · 架构：通用（ARM64 上验证） · 范围：`hypervisor/dm/hv_shell.c`

- 来源：[current-architecture](../../reference/arm/current-architecture.md) 第 8 节的已知缺陷「`vm_console <n>` 接受已停机的 VM」
- 风险：R1（EL2 shell 命令里只读的状态判断，除焦点外不改任何状态）。门禁和板上脚本都不会对已停机的 VM 执行 `vm_console`
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

`vm_console <n>` 不看 VM 的状态，焦点照样切过去。VM 已经停机时，没有 vCPU 读输入，用户敲的字都被丢弃，界面上也没有任何提示。ACRN 的 `vm_console` 对已断电的 VM 直接拒绝（"VM is not valid"）。

决定（2026-12-13）：照 ACRN 的做法拒绝，判断条件与 `vm_list` 的 halted 一致。

## 设计

- `cmd_vm_console` 在检查 id 之后、切换焦点之前判断：所有 vCPU 都是 OFF、并且 VM 不在暂停状态时，打印 `Error: VMn is halted.`，焦点不变。
- 暂停的 VM 照常接受：它的 vCPU 保留着状态，恢复后会读输入。
- 输出用 `vm_list` 里同一个词 halted，用户能把两条命令对上。

设计模式：无，只是现有命令处理函数里的一个守卫。

## 验证

- `test-qemu-shell` 加第二轮短的 QEMU 运行。VM1 换成 `sysoff` 用例：它一启动就 PSCI SYSTEM_OFF。VM0 仍在运行，所以平台不会断电。然后检查：
  1. `vm_list` 显示 VM1 halted；
  2. `vm_console 1` 打印 `Error: VM1 is halted.`，且没有 `[hv] console: VM1`；
  3. 第二次 `vm_list` 显示焦点仍在 VM0。
- 变异：去掉这个判断，第二轮的 3 项检查失败。
- 暂停的 VM 照常接受这一半没有用例，只经过代码审查：去掉 `!vm_is_paused` 不会让任何门禁失败。

## 不做

- 焦点已经在某个 VM 上、该 VM 随后停机时，焦点不会自动移走。用户进 shell 后能在 `vm_list` 里看到 halted。
- 静态 VM 重启期间处于暂停（`vm_list` 显示 paused），照常接受；只有 `vm_pause` 之前的一瞬会被拒绝。DM 拉起的 VM 在启动之前、以及 guest 复位到 DM 重新启动之间是 halted，会被拒绝，启动后重试即可。
