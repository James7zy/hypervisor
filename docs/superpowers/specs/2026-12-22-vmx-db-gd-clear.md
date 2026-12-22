# VMX：每次重新投递 #DB 时都清 DR7.GD

状态：完成（结果见文末）。Jira：HV-1。只涉及 x86 的 VMX。

## 背景

- 硬件在每一次投递 #DB 时都会清掉 DR7.GD（SDM 17.2.4），KVM 也会对它注入的每一个 #DB 清 GD。SVM 在上一片（2026-12-22-x86-dr7-gd）已经改成每次 #DB 拦截都清 GD。
- 而 VMX 的 `db_status` 只在 exit qualification 里带 BD 时才清 GD。如果 guest 在 GD 置位时遇到 TF 单步、断点或 ICEBP 产生的 #DB，handler 进入时 GD 仍然是置位的。
  - 后果：handler 第一次访问 DR 时会再触发一次 BD #DB，guest 多收到一次嵌套的异常。这个状态会自己恢复，但和硬件的行为不一致。
- 上一片的审查把它记为 nit。

## 设计（候选）

1. 在 vmx.c 的 #DB 分支里，凡是向量 1 的 #DB（包括硬件异常和 ICEBP 的类型 5），重新投递之前都清掉 VMCS_GUEST_DR7.GD。
   - `db_status` 里原来那段只在 BD 时清 GD 的代码，挪到分支外面统一处理，或者直接删掉。
2. **测试**：在 basic.S 里让 guest 置上 GD 和 TF，单步执行一条不访问 DR 的指令。期望：
   - 只收到 1 次 #DB；
   - 这次 #DB 的 DR6.BS 为 1；
   - handler 读到的 DR7.GD 为 0。
   
   用一个 #DB 计数器（handler 每次进入加一）来识别嵌套的那一次。
   
   注意：handler 读 DR7 的时候，GD 必须已经清掉，否则这次读本身就会触发嵌套 #DB。正因为如此，在 develop 的 VMX 上，计数会是 2，测试失败。
3. SVM 已经是每次 #DB 都清 GD，所以这个测试在 SVM 上应当通过。

## 验证

- **RED**：develop 上 vmx 失败（#DB 计数为 2），svm 通过。
- **关卡②**：只改 vmx.c，所以 vmx 的 target 重跑；svm 和 arm64 的二进制 sha 不变，结果沿用。

## RED 修正（2026-12-22）

- **测试提交 0087464d**（后来 cherry-pick 到修复之上成为 `12b60b66`，再并入审查 N1 成为 `275c743d`）：
  - 新增失败位 0x800000。payload 是 32 位，要 `shll $8`，所以这已经是最后一个可用的位。
  - `h_db` 的第一条指令是 `incl db_count`，所以嵌套进来的那次 #DB 也会被计数。handler 每次进入都会读 DR7。
  - 测两种情况：
    - 用 TF 单步一条 NOP：要求只收到 1 次 #DB、DR6.BS 为 1、GD 为 0；
    - 只在 VMX 上测，用 `#ifdef vmmcall` 区分：GD 置位时执行 ICEBP，要求只收到 1 次 #DB、GD 为 0。
- **develop 上的结果**：
  - vmx 失败，x1=0x800000xx。TF 和 ICEBP 两种情况的 db_count 都是 2，即各多出一次嵌套的 BD #DB。
  - svm 通过。
- **原型**（只改 vmx.c）：
  - 向量 1 的分支在重新投递之前，不论是硬件类型还是 ICEBP 的类型 5，一律清 GD；
  - `db_status` 只负责把 qual 合并进 DR6。
  
  原型在 vmx 上通过（11/11）。hwonly 变异体（只在硬件类型时清 GD）被 ICEBP 那个 case 杀掉。
- **SVM 上的 ICEBP 不测**：在 TCG 上，GD 置位时执行 ICEBP，handler 会被进入两次。
  - 原因是 ICEBP 产生的 #DB 不经过 #DB 的异常拦截（它另有自己的 ICEBP 拦截），由 CPU 直接投递，而 TCG 投递时不清 GD。这是 TCG 的偏差，hypervisor 这边插手不了，除非另开 ICEBP 拦截。
  - ~~记为已知缺口：真实 AMD 硬件上会怎样还不确定。~~
  - **审查更正（2026-12-22）**：这是 TCG 的偏差，不是 hypervisor 的缺口。
    - SVM 上 ICEBP 的 #DB 不能用 #DB 的异常拦截截下，由 CPU 直接投递。真实硬件在投递时清 GD（SDM 17.2.4）。
    - TCG 只在 `helper_get_dr` / `helper_set_dr` 里清 GD。
    - KVM 在 SVM 上也不设 ICEBP 拦截。
    - 建议：不开 ICEBP 拦截。
- **另一个现象**：~~SVM/TCG 上 TF 单步产生的 #DB，DR6 里在 BS 旁边还带着 BD（0x2000）。测试只检查 BS，没有继续追。~~
  - **审查更正（2026-12-22）**：这个 BD 不是 TCG 造成的。它是前面 GD case 留下的：DR6 的 BD 和 BS 都是粘滞位，那个 case 置上的 BD 一直留着。
    - 审查 N1 的处理：在 TF/ICEBP case 之前先把 DR6 复位成 0xFFFF0FF0，并加一项检查，要求 DR6 里没有 BD。
    - gate2 在两个 vendor 上都确认没有 BD（见「结果」）。

## 结果

- **提交**（基于 develop `58ba6ab2`）：
  - fix `a6e1c830`：`hypervisor/arch/x86/vmx/vmx.c` +11/−8。
    - 新增 `DR7_GD` 宏。
    - 对向量 1 的每一个 #DB，不论是硬件异常类型（3）还是 ICEBP 的类型 5，都在重新投递之前清掉 `VMCS_GUEST_DR7.GD`。
    - `db_status` 现在只负责把 qual 合进 DR6，不再清 GD。
    - 和 `red/proto.diff` 的差别只有两处：用 `DR7_GD` 代替 `(1ULL << 13)`，以及注释的措辞。
  - test `275c743d`：`tests/x86/guest/basic.S` +53/−2。
    - 它和 `12b60b66` 只差审查 N1：TF/ICEBP case 之前先把 DR6 复位成 0xFFFF0FF0，再加一项检查，要求 `last_dr6` 里没有 BD（0x2000）；失败位说明也相应改了。
    - `0087464d` 到 `12b60b66` 的差别只有修复本身（vmx.c）。
- **RED**（`rk3588-gates/xvgd/red/`）：
  - `develop-vmx.log`：rc=2，VM0 和 VM1 的 `x1=0x80000001`、`0x80000002`、`0x80000003`，也就是失败位 0x800000。
  - `develop-svm.log`：13 条 PASS、0 条 FAIL，rc=0。
  - `proto-vmx.log`：11 条 PASS、0 条 FAIL，rc=0。
  - `mut-hwonly-vmx.log`：rc=2，失败的形式和 develop 一样（x1=0x800000xx）。这个变异把清 GD 放回 `db_status`，只有硬件类型会走到。
  - 以下据协调者转述，日志只能部分支持：
    - TF 和 ICEBP 两种情况的 db_count 都是 2。`dbg-*.log` 是加了诊断 payload 的运行，我没有独立解码。
    - hwonly 是被 ICEBP 那个 case 杀掉的。日志里只看得到同一个失败位，分不出是哪一个 case。
- **审查**：PASS，有 nit，没有 Major 或 Minor。
  - 以下据协调者转述：
    - SDM 17.2.4 和 27.1 的依据成立。
    - 写 VMCS 是安全的，因为 GUEST_DR7 不在寄存器缓存里。
    - IDT-vectoring 的情况没有问题。
    - 0x800000 是 payload 的最后一位（见下面的约束）。
  - 以下我在本地源码里核对过：
    - KVM 的做法相同：linux-6.12.103 `arch/x86/kvm/x86.c:10440-10445`，投递 `DB_VECTOR` 时 `vcpu->arch.dr7 &= ~DR7_GD`。
    - KVM 在 SVM 上不设 ICEBP 拦截：`svm/` 里没有对 `INTERCEPT_ICEBP` 的设置，`SVM_EXIT_ICEBP` 只出现在 `svm.c:4657` 的指令模拟拦截表里。
    - APM 原句在 QEMU 的 `helper_icebp` 注释里：「that event is not interceptable by means of the #DB exception intercept」。我核对的是本地的 qemu-11.1.4，在 `target/i386/tcg/excp_helper.c:156`；9.2.4 树不在本机，协调者给的 150-154 行没有核对。
    - TCG 只在 `tcg/system/bpt_helper.c:248`、`:267`（`helper_get_dr` / `helper_set_dr`）清 GD。这是 11.1.4 的行号。
- **门禁**：
  - **`gate/`**（`12b60b66`）：

```
head 12b60b66 make X86=vmx test-x86 rc=0 time=109s [on-D-s0]
head 12b60b66 make test-x86 rc=0 time=111s [on-D-s1]
head 12b60b66 make X86=vmx test-x86 rc=0 time=103s [on-D-s0]
head 12b60b66 make test-x86 rc=0 time=111s [on-D-s1]
head 12b60b66 make X86=vmx test-x86-linux rc=0 time=218s [on-D-s0]
head 12b60b66 make X86=vmx test-x86-dm rc=0 time=307s [on-D-s1]
head 12b60b66 make X86=vmx test-x86-linux rc=0 time=261s [on-D-s0]
head 12b60b66 make host-test rc=0 time=9s [local]
head 12b60b66 self-tests rc=0 [local]
head 12b60b66 check-commit-message rc=0 [local]
head 12b60b66 done
```

    - 下面说的 diff，是把数字归一化、去掉构建命令行之后，比较 stdout 日志。
    - vmx test-x86 两次都是 11 条 PASS，svm 两次都是 13 条 PASS，都是 0 条 FAIL。
      - vmx 和 xgd `gate/` 的同名运行比，diff 为空。
      - svm 和 xgd `gate2/` 比，diff 为空。
    - vmx xlin ×2：都是 `x86 Linux PASS (VMX)`。
    - vmx x86-dm：`x86 DM PASS`。
    - 这三个和 msixq 门禁比，diff 都为空。
    - `host.log` 0 条 FAIL；两个 parser 的自检 PASS；fix 提交的 commit-msg 检查 rc=0（`commitmsg-fix.log`）。
  - **`gate2/`**（`275c743d`，并入 N1 之后）：

```
head 275c743d make test-x86 rc=0 time=121s [on-D-s0]
head 275c743d make X86=vmx test-x86 rc=0 time=112s [on-D-s1]
head 275c743d make host-test rc=0 time=9s [local]
head 275c743d check-commit-message rc=0 [local]
head 275c743d done
```

    - svm 13 条 PASS、vmx 11 条 PASS。两边 basic 的 VM0 都是 `x1=0xffffffff`，也就是没有失败位：新加的无 BD 检查没有触发。
    - 和 `gate/` 的同名运行比，diff 为空。
  - **二进制的 sha**（`stub-sha.txt`）：
    - 变了的：vmx `c7275bde…`（原来是 `4325a15d…`），vmx pf `2711affc…`（原来是 `b90ae8cb…`）。
    - 不变的：svm `70b2e44c…`、pfsvm `95ef7597…`、arm64 qemu_virt `e7e4f105…`、rk3588 `28e6d9ee…`、DM（arm64 `b4bfff70`、x86 `6dc20fe8`）。所以 svm 的 Linux、DM 结果沿用 xgd `gate2/`，arm64 沿用 msixq 门禁。
    - guest 的 `basic.bin` 在 gate 和 gate2 之间变了（svm `5c59bf53…` → `8bad693c…`，vmx `e42f10b7…` → `64ab92a4…`），这是 N1 改了测试的结果。
- **已知缺口和约束**：
  - basic.S 的失败位已经用到 0x800000，这是 payload 的最后一位（`fail << 8` 放在 32 位里）。下一个要加到 basic 里的测试，需要换一种报告方式。
  - 没有在真实硬件上跑。

