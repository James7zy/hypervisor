# Jira HV-1 下的切片：x86 guest 重新上线 CPU，INIT 送达运行中的 vCPU

状态：完成（Jira HV-1 下的切片；结果见文末）

## 背景

- ARM 上 guest Linux 的 CPU 下线、上线（`echo 0/1 > /sys/devices/system/cpu/cpu1/online`）已由
  `tests/run_linux_xvm_test.py` 覆盖：PSCI `CPU_OFF` 停下自己，兄弟 vCPU 再用 `CPU_ON` 拉起。
- x86 上，`vintr.c` 的 `deliver_ipi` 对 INIT 有一条 `shortcut:`：发给运行中 vCPU 的 INIT 被忽略，
  理由是重置它要先在它的 pCPU 上停下它。触发条件写的是"guest 要把下线的 CPU 重新上线时"。
- Linux x86 下线一个 CPU 时，这个 CPU 自己进 `play_dead`（没有 MWAIT 时是关中断的 `hlt` 循环），
  vCPU 并没有变成 OFF。重新上线时 BSP 发 INIT、SIPI、SIPI。INIT 被忽略，SIPI 也因为目标不是 OFF
  而被忽略，上线失败。这是 x86 相对 ARM 的功能缺口，QEMU 上可复现。

## 参考

- ACRN `vlapic_process_init_sipi`：INIT（非 deassert）把目标 `zombie_vcpu` 暂停并 `reset_vcpu(INIT_RESET)`，
  进入 wait-for-SIPI；之后的第一个 SIPI 启动它，第二个被忽略。ACRN 在发送方上下文里同步等目标停下。
- SDM Vol.3 10.4.7.3 / 10.6.1：INIT level de-assert 只对旧 82489DX 有意义，现代 CPU 忽略；
  wait-for-SIPI 状态之外的 SIPI 被忽略。

## 设计

模式对照（GoF）：沿用现有的 vCPU 状态机（State）和"标志 + kick，由目标在自己的 pCPU 上处理"的请求模式
（与 `vgic_flush`、`vcpu_state_step` 的用法一致），不引入新结构。放弃 ACRN 的同步等待：两个 vCPU
同时互发 INIT 时，发送方各自自旋等对方停下会互锁，guest 能借此让 hypervisor 卡死。

1. **INIT（mode 5，level=assert）发给非 vCPU0 且非 OFF 的目标**：
   在目标上置 INIT 待处理标志，按目标当前状态唤醒（BLOCKED）或 kick（RUNNING 在别的 pCPU）。
   INIT de-assert（level=0）保持忽略。vCPU0 保持现有的 `shortcut:`（BSP 只随 VM 重启）。
2. **目标在自己的 pCPU 上、下次进入 guest 之前**看到标志：清标志，走与 `park` 相同的
   `VCPU_EV_OFF`，回到 run loop；打印一行 `[hv] <virt>: VM%u INIT vCPU%u: waiting for SIPI`。
3. **SIPI 到达时目标还没处理完 INIT**（标志仍置位，状态非 OFF）：把向量锁存在目标上（只存第一个，
   与"第二个 SIPI 被忽略"一致）。目标在第 2 步变 OFF 后，若有锁存的向量，按现有 `start_ap` 的规则启动自己
   （认领 `on_claim`、复位、ON_PENDING、入队）。SIPI 到达时目标已经是 OFF：沿用现有 `start_ap`。
4. **VM 停止、复位**：`vm_reset` / 停止路径清掉 INIT 标志和锁存的 SIPI，复位后的 guest 不会继承它们。
5. 下线的 vCPU 回到 OFF 后，`deliver_ipi` 对 OFF vCPU 的既有规则（忽略固定 / 最低优先级中断）不变。

## 验收

- x86 Linux 门禁（`run_x86_linux_test.py`，VMX 与 SVM）新增一步：VM1（或 Service VM）
  `echo 0 > cpu1/online`，确认 `online` 变成 `0`，再 `echo 1`，确认 `0-1`，CPU1 重新执行一次任务
  （如 `taskset -c 1` 跑一个命令），并且 hypervisor 日志出现 INIT 行和随后的 SIPI 行。
  至少做两轮下线、上线。
- 现有 x86 门禁全部不变；`make test`、`test-linux` 不受影响（只改 x86）。
- host 测试：若决定逻辑（INIT/SIPI 在各状态下的处理）可以抽成纯函数，给它一个表驱动的小测试。

## 不做

- vCPU0 的 INIT（BSP 下线）。
- INIT 对 vLAPIC 以外状态的细节（MTRR、MCE 等：本工程不模拟）。
- NMI / SMI IPI。

## RED 修正（2026-12-21，RED 测试 40cb0520，原型 hv-artifacts/init/prototype.patch）

- **探测事实（develop，VMX 与 SVM）**：
  - 下线后 CPU1 在 `play_dead` 里反复执行 IF=0 的 HLT。
  - 上线时 guest 依次写 ICR：`0xC500` INIT assert → `0x8500` INIT de-assert → `0x699` SIPI ×2，全程约 1.2 ms。
  - 内核 10 s 后报 `CPU1 failed to report alive state`，`echo 1` 返回 EIO。
- **SIPI 必须锁存**：去掉锁存的变异体在 VMX Linux 门禁第 0 轮就失败。第一个 SIPI 确实先于目标停下到达。
- **de-assert 的判定**：ICR 的 level 位（bit 14）为 0 即视为 de-assert，丢弃（与 ACRN 相同）。
- **决定函数**：纯函数 `vlapic_startup_act(icr_lo, idx, off, pending, latched)`，放在 `vlapic.h`，
  返回 `VLAPIC_SU_DROP / INIT / START / LATCH`，host 测试 22 行表覆盖。
- **状态**：每个 vCPU 一个字（INIT_PEND、SIPI_LATCH 和向量），放在 vintr.c。
  发送方用 CAS 锁存，目标一次 exchange 取走，两者之间不会丢 SIPI。
- **钩子**：`x86_init_take(v)` 放在两个后端 `vcpu_arch_run` 的开头，在 irq flush 之前。
  - 顺序：先 `VCPU_EV_OFF`，打印 INIT 行，再 exchange。
  - 有锁存的 SIPI 时，在自己的 pCPU 上调 `start_ap`。`vcpu_arch_reset` 只改内存，`!launched` 使下一次 load 重建 VMCS/VMCB，run loop 不用改。
- **唤醒**：INIT 待处理期间 `x86_irq_wakeable` 返回真，否则 IF=0 的 HLT 不会醒。
- **清理**：`x86_vcpu_destroy`（`vm_reset` / `vm_destroy` 对每个 vCPU 都会调）清掉这个字；正在停止的 VM 由 `start_ap` 的 `stopping` 检查拒绝。
- **验收扩展**：DM 门禁的 VM2 也做两轮。它的 vCPU1 独占 pCPU3、下线时处于 BLOCKED，只有 DM 门禁能杀掉"去掉 kick/wake"和"把 de-assert 当成取消"两个变异体（共享 pCPU 的 VM1 会被重新调度，杀不掉它们）。

## 结果

- **提交**：
    - RED 测试 `40cb0520`（16:44，由 `a25f3ef1` amend 而来）。
    - GREEN `554c166b` / `41f6066c`（16:57）。
    - 修过期 INIT 之后是 `dbebb411` / `b399c869`（17:00），第 1 轮门禁跑在这一版上。
    - 折入审查之后，最终是 feat `3bac93ca`、test `c6d43a7c`（17:42）。相对 `b399c869` 只改了 `vintr.c`（M1、N1、N3）和 `vlapic_test.c`（M2）。
- **日志**：`hv-artifacts/rk3588-gates/init/`（`red/`、`gate/`、`r2/`）。
- **RED 探测**（`red/`）：
    - Linux 写 ICR 的顺序是 `0xC500` → `0x8500` → `0x699` ×2，全程约 1.2 ms。
    - `play_dead` 是 IF=0 的 HLT 循环。
    - develop 上 10 s 后报 `CPU1 failed to report alive state`，`echo 1` 返回 EIO。
    - VM1 的 vCPU1 与别的 vCPU 共用 pCPU，所以下线时是 RUNNING / RUNNABLE；VM2 的 vCPU1 独占 pCPU，所以是 BLOCKED。
    - **变异**：去掉锁存的变异由 Linux 门禁抓到；去掉 kick / wake、把 de-assert 当成取消的两个变异只有 DM 门禁抓得到。
- **GREEN 发现的 race 与架构师的决定**：
    - 问题：第二次 INIT assert 之后，OFF 的 vCPU 上会留下过期的 INIT_PEND。OFF 的 vCPU 不会再执行 `x86_init_take`，于是之后的每个 SIPI 都会被锁存，再也启动不了它。
    - 决定：发送方发布 INIT_PEND 之后若发现目标已是 OFF，就自己把这个字取走（`dbebb411`）。
- **第 1 轮门禁**（`b399c869`，`gate/sum`）：13/13 rc=0。验收 5 项，关卡② 8 项。

```
head b399c869 make X86=vmx test-x86-linux rc=0 time=135s [on-D-s0]
head b399c869 make test-x86-linux rc=0 time=282s [on-D-s1]
head b399c869 make X86=vmx test-x86-linux rc=0 time=157s [on-D-s0]
head b399c869 make test-x86-dm rc=0 time=288s [on-D-s1]
head b399c869 make X86=vmx test-x86-dm rc=0 time=215s [on-D-s0]
head b399c869 make test-linux rc=0 time=344s [on-D-s1]
head b399c869 make test rc=0 time=843s [on-D-s0]
head b399c869 make host-test rc=0 time=9s [local]
head b399c869 rk3588 build rc=0 time=5s [local]
head b399c869 make test-x86 rc=0 time=114s [on-D-s0]
head b399c869 make X86=vmx test-x86 rc=0 time=113s [on-D-s1]
head b399c869 make X86=vmx test-x86-dm rc=0 time=169s [on-D-s1]
head b399c869 make test-x86-dm rc=0 time=284s [on-D-s0]
```

  - **INIT / SIPI**：每次 Linux / DM 运行都有 2 对 `INIT vCPU1: waiting for SIPI` → `SIPI vCPU1 at 0x99000`，两行相邻。Linux 门禁里是 VM1，DM 门禁里是 VM2。
  - **fault 行**：0 条（据协调者）。transcript 里只有既有的 IOMMU DMA 隔离用例打印的 `DMA blocked … (fault N)`，与 mmap 门禁的完全相同。
  - **启动**：x86 的启动行集合与 mmap 门禁相同。
  - **其余**：
      - `make test` 58 项 ALL PASS；
      - `test-linux` 报 `Linux XVM PASS`；
      - `test-x86`：svm 13 项通过，vmx 11 项通过；
      - host-test 的 `vlapic` 542 条断言。
- **审查**：PASS，有几个 nit，没有 Major。
    - M1：先打印 INIT 行再进 OFF，日志的先后就不会抖动。
    - M2：表里加了 `0xCD00` 一行，断言增至 543 条。
    - N1：加了屏障的说明。
    - N3：补了大括号。
    - **没有采纳 N2**：发给 BLOCKED_IO vCPU 的 INIT，要等 DM 回应之后才生效。
    - 审查方对 `vlapic_startup_act` 跑了 13 个变异，抓到 12 个；存活的 1 个在 M2 之后能抓到。
- **第 2 轮门禁**（`c6d43a7c`，`r2/sum`）：8/8 rc=0。

```
head c6d43a7c make test-x86 rc=0 time=115s [on-D-s0]
head c6d43a7c make X86=vmx test-x86 rc=0 time=106s [on-D-s1]
head c6d43a7c make X86=vmx test-x86-linux rc=0 time=179s [on-D-s0]
head c6d43a7c make test-x86-linux rc=0 time=286s [on-D-s1]
head c6d43a7c make X86=vmx test-x86-linux rc=0 time=238s [on-D-s0]
head c6d43a7c make X86=vmx test-x86-dm rc=0 time=158s [on-D-s0]
head c6d43a7c make test-x86-dm rc=0 time=301s [on-D-s1]
head c6d43a7c make host-test rc=0 time=8s [local]
head c6d43a7c svm-xlin-solo make test-x86-linux rc=0 time=295s [on-D-s0]
```

  - **结果**：
      - `test-x86`：svm 13/13，vmx 11/11；
      - vmx xlin ×2、svm xlin、vmx x86-dm、svm x86-dm 都通过；
      - host-test 的 `vlapic` 543 条断言。
  - **stub 镜像 sha**（`r2/stub-sha.txt`）：svm `0074f134…`，vmx `b0e288bc…`。据协调者核对，与 GREEN 的相同。它们与第 1 轮（`b399c869`）的 `f78cdccc…` / `b422a83e…` 不同，这在预料之中：M1 改了 `vintr.c`。
  - **INIT / SIPI**：每次 Linux / DM 运行都有 2 对相邻的 INIT → SIPI。除了既有的 IOMMU DMA 隔离用例的那几行，没有 fault 行。
  - **启动**：`x86:` 启动行的集合与第 1 轮相同（据协调者）。
  - **svm xlin 的 rng 低值**：这次 svm xlin 与别的运行同时占着 D，rng 掉到 1355 次 ioeventfd、86720 B。单独重跑一次（`svm-xlin-solo`，295 s，PASS）得到 2059 次、131776 B，回到平常的范围。所以那次低值是 D 的负载造成的。
- **已知缺口**：
    - vCPU0 不接受 INIT。
    - INIT de-assert 直接丢弃。
    - 发给 BLOCKED_IO vCPU 的 INIT 会延后生效（N2）。
    - `vintr.c` 里那个字的协议没有 host 测试，只有 QEMU 门禁覆盖。
    - 广播或逻辑目标的 INIT 没有门禁跑过。
    - 屏障的论证只对 x86 成立。
    - 超过 2 个 vCPU 的 VM 没有测过 CPU 热插拔。
