# IOMMU 故障打印改为按请求者节流

> 日期：2026-12-24。关联：HV-4（PCI 直通与 IOMMU）。设计与两轮审查见 [spec](../superpowers/specs/2026-12-24-amdvi-stray-dma.md)；
> 调查与 RED 见 `hv-artifacts/rk3588-gates/sdma/red/scope.md`。QEMU 11.1.4 的差异单独记在
> [docs/debug](../debug/2026-12-24-qemu-11-amdvi-event-log.md)。起因是 [目录迁移报告](2026-12-22-guest-test-layout.md)「补充对照」里没有定位的失败。

## 问题：QEMU 11.1.4 上的 8 条拦截记录

- `make test-x86-dm`（SVM）在 QEMU 11.1.4 上失败：SR-IOV 一轮之前，`iommu_budget_ok` 发现日志里已有 8 条
  `[hv] IOMMU: DMA blocked: dev 0x30 (VM2) read 0x0`，额度已经用光，后面的“没有拦截”证明不了什么，于是断言失败。
- 同一份代码在 D 的 QEMU 9.2.4（带补丁）上通过，VMX 也通过。
- 要回答：这是谁发的 DMA，旧版上是不是被放行了（那就是隔离漏洞），根因在哪里。

## 答案：门禁自己的越界探针，两版都拦住了

- 8 条记录来自门禁 **设计好的隔离探针**：VM2 里 `insmod edu_dma.ko outside=0x41000000`，让借给 VM2 的 edu（0:6.0）去读 Service VM 的内存。
  它发生在借出、VM2 运行中、guest 驱动主动发起的时候，不在 quiesce、复位或归还时。
- **两个 QEMU 版本都拦住了，没有隔离漏洞**：
  - 9.2.4 拦下但不记事件（`amdvi_page_walk` 读到下一层 PTE 为 0 时直接返回，不记 IO_PAGE_FAULT）；
  - 11.1.4 拦下并记 IO_PAGE_FAULT，每 4 字节一条，一次 4 KB 探针 1024 条；
  - 两边 guest 都读回全 0，打印 `edu_dma: outside 0x41000000 blocked`。0x41000000 是 Service VM 的内核，内容非零，所以不是“恰好读到 0”。
- `read 0x0` 和根端口下 edu 被报成 `dev 0x0` 是 QEMU 11.1.4 的缺陷，hypervisor 的解码没错，详见 [debug 页](../debug/2026-12-24-qemu-11-amdvi-event-log.md)。
- hypervisor 的 AMD-Vi 页表、DTE 和归还时机都没有问题：quiesce 和归还之后再没有 `amdvi_page_fault` trace。

## 真正的缺陷：全系统只有一份打印额度

- `iommu_fault`（`common/mm/iommu.c`）只有一个 `static u32 faults`，三个后端（SMMUv3、VT-d、AMD-Vi）共用：前 8 条打印，之后每 1024 条打印一条。
  AMD-Vi 的其他事件（`others`）、SMMUv3 的其他事件（`others`）和 VT-d 的中断重映射故障（`ir_faults`）也各是一个全局计数。
- 一个设备在循环里出故障，就用光了 **所有** 设备的额度：一个 VM 借到的设备可以掩盖另一个 VM 设备的故障。真实硬件同样会为每个被拒的请求记事件，所以这不是 QEMU 才有的问题。
- 门禁的失败因此是对的，不能放宽额度。
- **在 arm64 develop 上复现**（`rk3588-gates/sdma/gate/probe-dev.log`，develop `ab89b231`，SMMUv3，临时探针，`make test-linux SDMA=1` rc=0）：
  - 实时 VM2 以 `--pt 0x10 --pt 0x300` 拿两个 edu；
  - edu 0:2.0（StreamID 0x10）被 `edu_dma outside=0x80080000` 绑定解绑 3 次，打印 `fault 1`…`fault 8`（地址 0x80080000 起，每 4 字节一条），之后的 3 轮一条都不打印；
  - 第二个 edu 3:0.0（0x300）的越界读在 VM2 里显示 `outside 0x80080000 blocked`，hypervisor **一行都没有打印**。
  - 探针里两个设备在同一个 VM；计数是全局的，换成两个 VM 结果一样。

## 修复：按请求者计数（`2aa5e189`）

新的计数表在 `common/mm/iommu.c`，独立于设备归属表；三个后端的“其他”报告都改用同一个入口 `iommu_fault_count(dev, kind, &who)`：

| 计数 | 归谁 | 什么时候清零 |
|---|---|---|
| 归属期间（OWNED） | 每个分配过的请求者一条，按种类（DMA / 其他）分开 | 换了一个 VM 归属时 |
| 收回之后（RELEASED） | 同一条目；设备收回后 DMA 还在跑（quiesce 失败）时用它 | 同上 |
| 从未分配（never） | 所有从未分配过的请求者共用，按种类分开 | 不清零 |

- **打印规则**：每个计数前 `IOMMU_FAULT_LOUD`（8）条打印，之后每 1024 条打印一条，带上总数。
- **同一个 VM 拿回同一设备**（重启，或用相同 id 重建的 DM VM）：计数接着走，所以反复重启刷不了屏；但每次分配或收回之后，每种报告的 **第一条** 总会打印（`again` 标志），任何 guest 从第一次故障起都不会是哑的。一次循环每种报告多出一行。
- **表的大小**：`IOMMU_FAULT_REQS` = 2 × `IOMMU_DEV_MAX`（16 条）。表满时换掉收回最久、当前没有归属的条目；有静态断言保证正被持有的请求者总有条目。这个上限写成了 `ponytail:` 注释。
- 计数在 `iommu_lock` 下更新；分配（`iommu_assign_group`）和收回（`release_slot`）时更新条目。

```mermaid
flowchart TD
    A["一条报告：请求者 dev，种类 kind"] --> B{"dev 在计数表里？"}
    B -->|否| N["never[kind]，名字 unassigned"]
    B -->|是| C{"当前有归属？"}
    C -->|是| O["OWNED 计数，名字 VMn"]
    C -->|否| R["RELEASED 计数，名字 released"]
    N --> P{"计数 ≤ 8，或 1024 的倍数，<br/>或分配/收回后的第一条？"}
    O --> P
    R --> P
    P -->|是| Y["打印，带计数"]
    P -->|否| Z["不打印"]
```

### 新的日志格式

每一行都写明请求者的归属：`VMn`、`released`（分配过、已收回）或 `unassigned`（从未分配）。

```
[hv] IOMMU: DMA blocked: dev 0x%x (VMn | released | unassigned) read|write 0x%lx (fault %u)
[hv] SMMUv3: event 0x%x StreamID 0x%x addr 0x%lx (<归属>, event %u)
[hv] AMD-Vi: event %u dev 0x%x addr 0x%lx (<归属>, event %u)
[hv] VT-d: interrupt blocked: dev 0x%x handle 0x%x reason 0x%x (<归属>, fault %u)
```

例如 `[hv] IOMMU: DMA blocked: dev 0x30 (released) read 0x41000000 (fault 1)`、
`[hv] VT-d: interrupt blocked: dev 0x248 handle 0x12 reason 0x22 (VM2, fault 1)`（后者取自门禁自检）。

- `DMA blocked` 一行原来就带归属，只多了 `released`。
- SMMUv3、AMD-Vi 的其他事件和 VT-d 的 `interrupt blocked` 原来不带归属，计数也是全局的；现在括号里先写归属，再写计数。

## 测试（`eebb725e`）

- `tests/host/iommu_test.c`：按请求者计数（第 9 条不打印、别的请求者不受影响）、同一 VM 再拿回时接着计数、换 VM 时从 1 开始、收回后的 `(released)` 计数、计数表满时换掉收回最久的条目、未分配的共用计数，以及各后端“其他”报告的同一规则。
- `run_x86_dm_test.py` 的 `iommu_budget_ok(log, devs)`：只数本轮要用的请求者（PF 0x200 和两个 VF），不管它们当前是被持有还是已收回，**另外加上所有 `(unassigned)` 行**；溢出提示仍是全局的。
  - 判断没有放宽：本轮请求者自己的额度用光，或者共用的“从未分配”额度用光，都会失败。
  - 自检覆盖：别人的额度用光不影响本轮；本轮某个请求者用光（持有中、已收回、其他种类）都失败；`(unassigned)` 用光失败。
- `run_x86_linux_test.py`，三处测试侧的修正：
  - **`nmi_idle` 只认停在 HLT 的 CPU**：`skipped: idling` 一行，或者 `default_idle` 是可靠帧、上面没有 `<IRQ>` 段（有的话说明 HLT 已经被中断唤醒）。最多问 3 次 backtrace（`nmi_ask`），因为空闲 CPU 可能正好在两次 HLT 之间被问到；3 次都没停在 HLT 就失败。不再放宽 RIP 的范围。
    - 起因：x2vf 门禁里那次 flake，CPU1 的 NMI 落在 `schedule_idle` 下的 `finish_task_switch`。
    - 自检收录了那份真实 trace（后面跟一份停在 HLT 的）、被中断唤醒的一份、3 份卡在别处的反例，并跑了提问循环。
  - **调度 picks 检查给 VM1 一点负载**：在 2 s 的 trace 窗口里，VM1 的 CPU0 上跑一个每秒醒一次、20 s 后自己结束的 sleeper。原因见下面「GREEN 阶段」。
  - **被 hypervisor 行切断的回复不再漏出一截结束标记**：`guest_lines` 会去掉被切下的那一截（例如 `alive` 后面跟着 `GATE_149`），有自检用例。gate2 的 xpick-svm-2 就是因为这个在 DM 存活检查上失败的（`alive\nGATE_149`）。
- `run_linux_xvm_test.py`：只改一条注释，说明 SMMU 故障为什么一定能看到。

## 第一版设计在审查中失败

- 第一版（fix `ff5c84e4`，test `98bb6f4b`）把计数挂在设备归属表项上：每次分配从 0 开始；收回的设备在表项被重用之前单独计数。
- 关卡② 审查第 1 轮 FAIL（strike 1），意见据 spec 记录：
  - m1、m2：收回设备的计数随表项重用而丢失；
  - m4：每次分配都清零，guest 反复重启就能重新刷屏；
  - m3：门禁漏看共用的“从未分配”计数；
  - m5：`nmi_idle` 放宽 RIP 范围后证明力变弱。
- 那一版的门禁矩阵在审查结论出来后被叫停，`make test` 和 `test-linux` 被中途杀掉，没有结果；只有 develop 上的 `probe-dev` 跑完了（`gate/sum`）。
- 重做成上面的独立计数表。第 2 轮审查：PASS with nits（据协调者转述）。

## 门禁

关卡② 门禁都在 D 的 QEMU 9.2.4 上。fix 都是 `2aa5e189`；大部分在 test `808ea123` 上跑（`rk3588-gates/sdma/gate2/sum`），
随后四次在 `0eacf7ac` 上跑（`green3/`），最后一次在最终的 `eebb725e` 上跑（`green4/`；它比 `0eacf7ac` 只多 VM1 sleeper 的次数 5→20 和一条 `guest_lines` 自检）。这几个 test 提交之间只有测试文件不同，hypervisor 二进制相同（`gate2/shas.log`：6 个 hypervisor 和 2 个 DM 都与 pin 一致）。

| 项目 | 提交 | 次数 | 结果 |
|---|---|---|---|
| `make host-test` | `808ea123` | 1 | rc=0，98 条 PASS，0 条 FAIL，sanitizer 0 |
| 测试脚本自检（5 个）、`tests/checks` 3 项、`vmx_controller_test` | `808ea123` | 各 1 | 全部 rc=0 |
| `make test` | `808ea123` | 1 | rc=0（1013 s），ALL PASS |
| `make test-linux` | `808ea123` | 2 | 都是 rc=0（340 s、341 s） |
| `make test-soak` | `808ea123` | 1 | rc=0，`SOAK PASS seconds=1801` |
| `make test-x86`（svm / vmx） | `808ea123` | 各 1 | 都是 rc=0 |
| `make test-x86-dm`（svm / vmx） | `808ea123` | 各 2 | 都是 rc=0 |
| `make test-x86-linux` svm | `808ea123` | 3 | 都是 rc=0 |
| `make X86=vmx test-x86-linux` | `808ea123` | 1 | rc=0 |
| OP-TEE `dm_tee` | `808ea123` | 1 | rc=0 |
| `make test-x86-linux` svm | `0eacf7ac` | 2 | 都是 `x86 Linux PASS (SVM)`，`CPU1 halted (ask 1)` |
| `make X86=vmx test-x86-linux` | `0eacf7ac` | 1 | `x86 Linux PASS (VMX)` |
| `make test-x86-dm` svm | `0eacf7ac` | 1 | `x86 DM PASS` |
| `make test-x86-linux` svm | `eebb725e` | 1 | `x86 Linux PASS (SVM)`，`CPU1 halted (ask 2)`，VM1 vCPU0 x17 |
| commit 信息检查（`2aa5e189`、`808ea123`、`eebb725e`） | | 各 1 | 都是 rc=0 |

**临时探针**（不是固定的门禁步骤）：

- **arm64 修复后**（`gate2/probe-fix.log`，`make test-linux SDMA=1` rc=0）：和 develop 上的 `probe-dev` 一样，`--pt 0x10 --pt 0x300`。
  - 0x10 刷满之后，0x300 照样打印 `fault 1` 到 `fault 8`；develop 上它一行都没有。
  - 之后同一个设备 destroy 再重建，每一轮只打印 **一行**（`fault 385`、`513`、`641`、`769`）：同一个 VM 拿回设备时计数接着走，只有分配后的第一条打印。
- **picks 修正**（`gate2/xpick-*`，`808ea123` 加上 sleeper）：svm 3 次里第 1、3 次 PASS；第 2 次 rc=2，失败在 picks 之后的 DM 存活检查（`alive\nGATE_149`），就是上面那个结束标记的问题，同一 slot 的转录被第 3 次覆盖了。vmx 1 次 PASS。

**RK3588（ROC-RK3588-RT）**，`rk3588-gates/sdma/board/sum` 和两份日志：

| 项目 | 次数 | 结果 |
|---|---|---|
| 板上 Linux 门禁（`hv-boot-linux.py`）：hypervisor `09deef80`（`rk3588_defconfig`，`HV_GUEST=linux_smmu`） | 2 次上电 | 第 1 次脚本 rc=1，第 2 次 rc=0 |

- 两次都是：VM1 直通的 RTL8125B 在 SMMUv3 后面工作（`eth0: Link is Up - 1Gbps/Full`），VM2 应答，`--reclaim` 一步的输出符合预期，带 PMU 的 VM2 有采样；日志里 0 条 `DMA blocked`、0 条 `SMMUv3: event`。第 2 次脚本最后打印 `both VMs answered`。
- hypervisor 由 docs 提交改写前的 `1f20794e` 导出构建，代码与 fix `2aa5e189` 加 test `eebb725e` 相同（`sum`：改写只动了文档）。
- 第 1 次的 rc=1 是脚本的问题：等待 `REC-ALIVE` 的模式没有匹配串口的 `\r\r\n` 行尾（已改成 `\r*`）。这一次所有检查打印的都是预期内容；第 2 次 rc=0。
- 板上的 initramfs 换了 `hyper-dm`（`62d0da75` → `853480fa`）和 `hsm.ko`（`291090c8` → `82810cfd`，vermagic 与未定义符号都相同）；跑完后板子的 `linux/` 已恢复原样。
- **按请求者的新日志行在硬件上没有出现过**：板上唯一的 DMA 设备没有任何被拦下的访问，所以这里只证明修复不打扰正常的直通。

GREEN 阶段的 smoke（`rk3588-gates/sdma/green2/`）：

- D 的门禁 QEMU 9.2.4：`test-x86-dm` svm 与 vmx 都是 `x86 DM PASS`；`test-x86` vmx、`test-qemu-smmu` 通过；arm64 `Linux XVM PASS`。
- `test-x86-linux` svm：第一次在调度 picks 一步失败（`pk[0]` 断言：2 s 窗口里 pCPU0 只记到 VM0 vCPU0 的 `(0, 0, 0)`，没有 VM1 vCPU0 的 `(0, 1, 0)`），重跑 `x86 Linux PASS (SVM)`。
  - **这是测试的过时假设，不是丢了唤醒**。空闲 HLT 改为 block 之后（[idle HLT spec](../superpowers/specs/2026-12-23-idle-yield-pingpong.md)），空闲 vCPU 不再每个时间片被挑一次。
    VM1 是 NO_HZ 空闲、CPU0 上没有排定时器时，可以正当地睡得比 2 s 窗口长得多。
  - 证据（`gate2/xidle-1.log`、`xidle-1-gaps.txt`，临时探针，40 s 窗口）：VM1 vCPU0 一次睡了 14.1 s，其间没有待处理的事；之后问它，0.36 s 内答了 `pong`。
  - 测试因此在窗口里给 VM1 一点负载（见上面「测试」）。
- QEMU 11.1.4：`test-x86-dm` svm **按预期失败**在 `iommu_budget_ok`：除了 edu 0x30 自己的 8 条，还有 8 条 `dev 0x0 (unassigned)`。
  这是 11.1.4 丢了总线号，把根端口下的 edu 报成 0x0，用光了共用的“从未分配”额度。见 [debug 页](../debug/2026-12-24-qemu-11-amdvi-event-log.md)。

## 已知缺口

- **从未分配过的请求者共用一个计数**，包括别名（alias）和同一隔离组里的其他设备：其中一个刷屏，其余的看不见。
- **被挤出计数表的请求者算作从未分配**，并入共用计数。
- **Service VM 在两个 VM 之间来回转交同一设备**：每换一次 VM 计数清零，每次重新打开 8 行。
- **设备换手之后才被取出的记录**（100 Hz 轮询）算在新归属者头上：RID 是对的，归属可能是下一个。
- ~~**没有在 RK3588 或真实 x86 上跑过**，只在 D 的 QEMU 上验证。~~ 2026-12-24 补：RK3588 上跑过 2 次（见「门禁」），但按请求者的新日志行在硬件上没有出现过，因为板上唯一的 DMA 设备没有被拦下的访问。真实 x86 上仍然没有跑过。
