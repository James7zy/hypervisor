# x86 Linux profile：两个 Linux VM 重新共用 pCPU（解除 shortcut）

日期：2026-12-16｜Jira：HV-280（AMD，QEMU）｜时间盒：半天

## 为什么

ARM 上能用 QEMU 做的 Jira 项都已经做完：
- HV-34 剩下的是 RK3588 上板，要等用户决定是否刷 OP-TEE；
- HV-65、HV-67 待确认，或依赖上板；
- HV-292 需要真机；
- HV-276、HV-290 的 ARM 部分已经完成；
- HV-69 的 ARM 部分已经完成，packed ring 已决定不做。

按 ARM > AMD > Intel 的优先级，下一项取 AMD 在 QEMU 上能推进的最高优先级票：**HV-280**（Bug，High）。

HV-280 的根因已经查清（docs/debug/x86-mttcg-ignne-race.md）：是 QEMU 9.2.4 MTTCG 的 `cpu_clear_ignne` 竞态，不在我们的代码里。当时为了绕开它加了一个 shortcut，写明的解除条件是"gate 用的 QEMU 带上修复"。

这个条件现在已经满足：D 上 gate 容器里的 `/opt/qemu` 是 9.2.4 加两个 x86 TCG 修复（2026-12-10 起），所有 QEMU 门禁都在 D 上跑。用户保留的决定（换掉本机 `/usr/local/bin` 的 QEMU、向上游报告）都不涉及。

## 做（候选，RED 审计后定）

- `hypervisor/arch/x86/board/qemu_pc/board.h`：去掉 `BOARD_LINUX2_VCPU_PCPU {2, 3}`，让 VM1 回到 {0, 1}（vm_configs.c 的默认值，与 arm64 的 2x2-on-2 一致）；`BOARD_DM_VM_VCPU_PCPU` 从 {4, 5} 改为 {2, 3}。
- 同步 gate 的拓扑断言（test-x86-linux、test-x86-dm 的 run_x86_* 脚本、x86_guest_layout_test 等）。
- 审计 pCPU 数量：x86 gate 的 `-smp` 和 `NR_CPUS` 是否原本为 6 个 pCPU 而加。如果是，评估要不要缩回 4。**最小改动优先**：缩回不是必需的，就不做。

## 验收（HV-280 原文）

1. VM1 共用 pCPU0/1，`make test-x86-linux` 在 D 上连续 3 次全绿，SVM 和 VMX 都要跑。
2. 全量关卡②，其中 test-x86-dm 两次。
3. 本机回退路径（stock QEMU）仍然会出这个竞态：在 shortcut 原来的位置注明，门禁只在 D 的修复版 QEMU 上可靠。

## 不做

- 换掉本机 QEMU、向上游报告：用户保留。

## RED 之后补定
- **依赖当前 pin 的地方**：
    - board.h 的 shortcut 和两个 pin 宏；
    - vm_configs.c 的两个 `#ifdef`；
    - board.mk 的 `board-nr-cpus := 6`，由 3135625d 为这个 shortcut 加上；
    - run_x86_test.sh 和 run_x86_linux_test.py 的 `-smp 6`；
    - boot.txt 和 wx.txt 里 pCPU4/5 上线的行；
    - run_x86_linux_test.py 的拓扑、affinity、pick、real-time 段，以及 run_x86_dm_test.py 的 `--cpu_affinity 5,4`。

  DM 的 C 代码和 x86 gate 镜像都不依赖 pCPU 编号，镜像不用换。
- **NR_CPUS 缩回 4（`-smp 4`），这是必需的**：
    - VM 只在 pCPU0-3 上，pCPU4/5 永远不会 pick，也就不会有 trace 记录；
    - 而 x86 Linux 门禁要求每个 pCPU 至少 64 条记录（da28fbde，在 12-03 那次共用实验之后加的）；
    - 缩回 4 也与 board.mk 自己的注释和 arm64 一致。

  变异：保持 6 个 pCPU 时，`used == (1<<NR_CPUS)-1` 失败。
- **测试**：
    - `x86_guest_layout_test` 改为链接 qemu_pc 板的 `vm_configs.c`，断言 VM0 {0,1}、VM1 {0,1}、VM2 {2,3}，每个 pCPU 都有 VM 在用；RED 有 4 条失败。
    - gate 脚本和 expect 改成新布局，affinity 拒绝行与 arm64 完全一致；pCPU0 的 pick 期望 `{(0,0,0),(0,1,0)}`。
- **决定**：
    - `BOARD_DM_VM_VCPU_PCPU {2,3}` 保留：layout test 的 `GUEST_NR_VCPUS` 检查要用它。
    - VM1 的 pin 宏连同 `#ifdef` 一起删掉：已经没有别人定义它。
    - pick 断言沿用 arm64 的写法；如果 x86 TCG 上 VM1 在 2 s 窗口里没有被 pick 到，再按门禁结果放宽。

### 最终提交

- RED 提交 `2fd34bf3`，在 develop `8fff48ae` 上。
- GREEN：feat `705e1e26`，RED 重放为 test `61de95b3`；验收和关卡② 都在 `61de95b3` 上跑。
- 审查 minor 1 改了 vmx.c 的一处注释，feat 改为 `742cc354`，test 再重放为 `82f23d04`。两者与 `61de95b3` 只差这处注释（`git diff 61de95b3 82f23d04`），门禁证据照样适用。
