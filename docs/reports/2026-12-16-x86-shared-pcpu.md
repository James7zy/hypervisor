# x86：两个 Linux VM 重新共用 pCPU，解除 shortcut：切片报告

> 日期：2026-12-16。HV-280（AMD，QEMU）。解除 [IGNNE 竞争调试记录](../debug/x86-mttcg-ignne-race.md)里为绕开 QEMU 竞争而加的 shortcut。设计见 [spec](../superpowers/specs/2026-12-16-x86-shared-pcpu.md)。

## 为什么要做

- x86 qemu_pc 板为了绕开 QEMU 9.2.4 多线程 TCG 的 `cpu_clear_ignne` 竞争，让 VM1 不与 VM0 共用 pCPU（VM1 在 pCPU2/3，VM2 在 pCPU4/5，6 个 pCPU）。shortcut 写明的解除条件是“gate 用的 QEMU 带上修复”。
- 这个条件已经满足：D 上 gate 容器的 `/opt/qemu` 是 9.2.4 加 IGNNE 和 EVENTINJ 两个修复，所有 QEMU 门禁都在 D 上跑。本机 `/usr/local/bin` 的 stock QEMU 9.2 仍有竞争；换掉它、向上游报告仍由用户决定。

## 改了什么

| commit | 内容 |
|---|---|
| `742cc354` | qemu_pc：去掉 shortcut 和 `BOARD_LINUX2_VCPU_PCPU`，VM1 回到 vm_configs.c 的默认 {0, 1}，与 VM0 共用；`BOARD_DM_VM_VCPU_PCPU` 从 {4, 5} 改为 {2, 3}；`board-nr-cpus` 6 → 4；删掉 vm_configs.c 里已无人定义的 `#ifdef`；vmx.c 的 VMCS 页数注释改为 48。4 个文件，+16/-24。 |
| `82f23d04` | `x86_guest_layout_test` 链接 qemu_pc 板的 `vm_configs.c`，断言 VM0 {0,1}、VM1 {0,1}、VM2 {2,3}，且每个 pCPU 都有 VM 在用；gate 脚本 `-smp 4`；boot.txt、wx.txt 去掉 pCPU4/5；x86 Linux 与 DM 门禁的拓扑、affinity、pick、real-time 段改成新布局，affinity 拒绝行用 arm64 的写法。7 个文件，+84/-59。 |

- **NR_CPUS 必须缩回 4**：VM 只在 pCPU0-3 上，pCPU4/5 永远不会 pick，也就没有 trace 记录；而 x86 Linux 门禁要求每个 pCPU 至少 64 条（`da28fbde`，在 12-03 那次共用实验之后加的）。缩回 4 也与 arm64 一致。
- **vmx.c 注释**（审查 minor 1）：VMCS 页数 = NR_VMS × VCPUS_PER_VM × NR_CPUS = 3 × 4 × 4 = 48。旧注释的 36 早于 `e4d18d46`；审查者算的 24 假定每 VM 2 个 vCPU 槽位。
- DM 的 C 代码和 x86 gate 镜像都不依赖 pCPU 编号，没有换。

```mermaid
sequenceDiagram
    participant P0 as pCPU0
    participant P1 as pCPU1
    participant P23 as pCPU2/3
    Note over P0,P1: VM0（Service VM）vCPU0/1 与 VM1 vCPU0/1 共用，10 ms 时间片轮转
    P0->>P0: pick VM0 vCPU0 / VM1 vCPU0
    P1->>P1: pick VM0 vCPU1 / VM1 vCPU1
    Note over P23: DM 拉起的 VM2 vCPU0/1（--cpu_affinity 3,2）
    Note over P0,P23: 4 个 pCPU 都有 trace 记录（≥ 64 条/pCPU）
```

### 设计模式

- 不新增结构：回到 `vm_configs.c` 的默认亲和与 arm64 的 2x2-on-2，删掉板级覆盖宏。

## 验证

- **host 测试**：`x86_guest_layout` 187 条断言；`make host-test` 共 95 行 PASS。
- **RED**：RED 提交 `2fd34bf3` 在 develop `8fff48ae` 上（`hv-artifacts/x86share/red-host.txt`），4 条失败：

```
FAIL tests/host/x86_guest_layout_test.c:142: vm_configs[i].vcpu_pcpu[c] == want[i][c] && vm_configs[i].vcpu_pcpu[c] < NR_CPUS
(同一行共 4 次)
x86_guest_layout FAIL (187 assertions)
```

- **变异**：保持 6 个 pCPU 时 `used == (1U << NR_CPUS) - 1U` 失败（`mutant-nrcpus6.txt`）；审查者的 4 个变异都被测到。
- **HV-280 验收**（全部在 D 的修复版 QEMU 上，每个日志第一行都是 `remote-gate: D slot 0`；候选 `61de95b3`）：

```
head 61de95b3 make test-x86-linux (svm) #1 rc=0 time=309s [D-ok on-D-s0]
head 61de95b3 make test-x86-linux (svm) #2 rc=0 time=274s [D-ok on-D-s0]
head 61de95b3 make test-x86-linux (svm) #3 rc=0 time=278s [D-ok on-D-s0]
head 61de95b3 make X86=vmx test-x86-linux #1 rc=0 time=112s [D-ok on-D-s0]
head 61de95b3 make X86=vmx test-x86-linux #2 rc=0 time=121s [D-ok on-D-s0]
head 61de95b3 make X86=vmx test-x86-linux #3 rc=0 time=122s [D-ok on-D-s0]
head 61de95b3 make test-x86-dm (svm) #1 rc=0 time=113s [D-ok on-D-s0]
head 61de95b3 make test-x86-dm (svm) #2 rc=0 time=109s [D-ok on-D-s0]
head 61de95b3 make X86=vmx test-x86-dm #1 rc=0 time=59s [D-ok on-D-s0]
```

  - 6 次 `test-x86-linux` 都没有三重故障，也没有 SVM 退出 0x7f（SHUTDOWN）。
  - pCPU0 的 pick 集合恰好是 VM0 与 VM1 的 vCPU0（门禁断言 `{(0,0,0),(0,1,0)}`，6/6 通过）。
  - 每个 pCPU 的 HSM trace 记录最少 8986 条（svm #3 的 pCPU3），远高于 64。
  - 拓扑：VM0 0-1、VM1 0-1、VM2 2-3（门禁断言）。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/x86share/`（`sum`、各项 `*.log`；验收在 `xlin-*.log`、`xdm-*.log`）。候选 `61de95b3`，8 项全部 rc=0：

```
head 61de95b3 make test-linux rc=0 time=352s [on-D-s0]
head 61de95b3 make host-test rc=0 time=7s [NOT-ON-D]
head 61de95b3 make test rc=0 time=804s [on-D-s0]
head 61de95b3 make test-x86 (svm) rc=0 time=111s [on-D-s0]
head 61de95b3 make X86=vmx test-x86 rc=0 time=112s [on-D-s0]
head 61de95b3 rk3588 build rc=0 time=6s [NOT-ON-D]
head 61de95b3 make test-x86-dm (svm) rc=0 time=113s [on-D-s0]
head 61de95b3 make X86=vmx test-x86-dm rc=0 time=51s [on-D-s0]
```

- `test-x86` 在 svm 和 vmx 下都启动出 `x86: ACPI MADT: 4 CPUs`。
- 最终提交 `742cc354` / `82f23d04` 与 `61de95b3` 只差 vmx.c 的一处注释（`git diff 61de95b3 82f23d04`），以上证据照样适用。
- 没有换 gate 镜像，DM 没有改动。

## 独立审查

PASS，带 minor：

- **minor 1**：vmx.c 的 VMCS 页数注释过时。feat 已改为 48（见上）。
- **minor 2**：文档过时。本次文档提交修正：[x86 架构](../reference/x86/architecture-x86.md)的两 VM 布局与 trace 段、[ADR-0038](../adr/0038-dm-launched-vm-ram-from-service-vm.md) 的 x86 VM2 修订、[调试记录](../debug/x86-mttcg-ignne-race.md)的“解除”一节。
- **minor 3**：pCPU0 pick 的精确集合检查依赖 TCG 的时序，但 6/6 通过，接受。
- **nit**：Makefile 里的 sed 可以接受；`-smp 4` 是写死的，没有取 `HV_NR_CPUS`，下次改这些行时一并收进来；不需要 `[kernel]` 行。
- 4 个变异都被测到。

## 墙钟

- 09:29 上一片文档提交 `8fff48ae` 之后开始：09:34 RED 提交（`2fd34bf3`）；09:37 GREEN（`705e1e26` / `61de95b3`）；验收约 09:40 到 10:05，关卡② 到约 10:31；10:32 按审查改 vmx.c 注释（`742cc354` / `82f23d04`）；本文档约 10:40。总共约 70 分钟，在 spec 的半天时间盒内。

## 已知缺口

- **本机 stock QEMU 的回退路径不可靠**：`/usr/local/bin` 的 QEMU 9.2 没有修复，共用 pCPU 时仍会三重故障（按根因判断，本片没有在 stock QEMU 上重跑）。x86 Linux 门禁只在 D 的修复版 QEMU 上可靠；换掉本机 QEMU、向上游报告由用户决定。
- **`-smp 4` 写死**，没有取 `HV_NR_CPUS`（审查 nit）。
- **pCPU0 pick 的精确集合依赖 TCG 时序**（审查 minor 3）。
