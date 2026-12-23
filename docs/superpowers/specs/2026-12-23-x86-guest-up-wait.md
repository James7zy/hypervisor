# x86 gate：等待「guest up」时不再被 printk 打断（只改测试，限时）

状态：完成（结果见文末）。Jira：HV-1。来源：2026-12-23-svm-smp-boot-hang 的附带发现 1。

## 问题

- `run_x86_dm_test.py:850` 等待的正则是 `x86 guest up: (\d+) cpu`；`run_x86_linux_test.py` 的 669、1041、1042、1196 行用的是同一个写法（`x86 guest up: 2 cpu`）。
- guest init 打印这一行的时候，内核的 printk 可能插到行的中间，例如 `[vm2] x86 guest up: 4 [ 2.584746] clocksource: ...`，下一行才是 `[vm2] cpu`。这时正则匹配不上，明明是正常启动，也会等到超时失败。在约 490 次启动里出现过 1 次（xsmp/red/svm-g-transcript.log:14065）。
- 另外，下一次真的卡住时，gate 什么现场都留不下。

## 决定

1. **改正则**：所有 x86 gate 里的「guest up」等待都只匹配 `x86 guest up: (\d+)`，CPU 个数照样用捕获组比较。
2. **超时时留下诊断信息**：在「guest up」等待超时的时候，如果 QEMU 包装类能够用几行代码打开 monitor socket，就 dump 一次 `info registers -a` 写进日志，然后照样失败。
   - hypervisor 内部状态的 `xp` dump 不做：地址要从 ELF 里取，太脆弱。
   - 如果加 monitor 要改 Qemu 类，而且超过 20 行左右，就只改正则，把 dump 记成已知缺口。
3. **必须有自检**：self-test 里要加一个 case，喂一段被 printk 打断的 transcript，旧正则匹配不上，新正则能匹配上。
4. 只改测试，不需要换镜像。

## 结果

- **提交**：test `ac6b48c4`（基于 develop `5549efe9`）。改了两个文件：`tests/run_x86_linux_test.py` +66/−6，`tests/run_x86_dm_test.py` +3/−3。
  - **`guest_up(q, cpus, timeout, prefix, mark)`**：只匹配 `GUEST_UP = r"x86 guest up: (\d+)"`，再用捕获组比较 CPU 个数。所有「guest up」等待都改用它：`run_x86_dm_test.py:850`，以及 `run_x86_linux_test.py:729`、`:1101`（带 `mark`）、`:1255`。这就是「问题」里列出的 5 处，原来 1041/1042 两行合成了一处。
  - **monitor socket**：`qemu_argv` 给 QEMU 加上 `-monitor unix:build/x86-qemu-mon.sock,server=on,wait=off`。两个 gate 在退出时 `MON.unlink(missing_ok=True)`。只有 `run_x86_linux_test` 和 `run_x86_dm_test` 调用 `qemu_argv`（`run_x86_dm_test.py:947`、`run_x86_linux_test.py:266`、`:624`）。
  - **超时的时候**：往日志里写 `[gate] VM2 not up: ` 加上 `info registers -a` 的输出（ANSI 转义去掉），然后重新抛出 `TimeoutError`。`monitor()` 遇到 `OSError` 只返回原因，不会把超时吞掉。
  - **自检**（`self_test()`）覆盖五点：
    - 被 printk 打断的那一行：旧正则匹配不上，新正则匹配到 `4`；
    - 正常的 `x86 guest up: 2 cpu` 也能匹配；
    - `mark` 之后已经有这一行时不再等待；
    - 个数不符时断言失败（审查 M1，已并入）；
    - 超时会写日志并重新抛出。
  - 这一行唯一的打印者是 `tests/x86/linux/build.sh:96`（`echo "x86 guest up: $(nproc) cpu"`）。
  - **提交的演变**：门禁在 `74d3bffa` 上跑；之后并入 M1，成为 `ac6b48c4`。两者只差 `run_x86_linux_test.py` 自检里的 5 行，即个数不符的那个 case。
- **RED**（`rk3588-gates/xgup/red/`）：
  - `selftest.log`：两个 parser 的自检 PASS。
  - **强制超时**（`forced-timeout.log`）：
    - 前缀改成不可能匹配的 `nopex86`，结果 `TimeoutError: timeout: '\[vm2\]\ nopex86 guest up: (\d+)'`，rc=2。
    - 对应的串口记录 `forced-timeout-transcript.log` 第 901 行是 `[gate] VM2 not up: QEMU 9.2.4 monitor …`，后面在 904、938、972、1006 行有 `CPU#0` 到 `CPU#3` 四段寄存器。
  - `svm-dm.log`：svm 的 DM gate 一开始 D 连不上，重试之后跑通，`x86 DM PASS`，rc=0。
  - 另外两次是基础设施失败，没有在本机跑 QEMU：
    - `svm-dm-ssh-dropped.log`：ssh 中途断开，rc=255；
    - `svm-dm-unreachable.log`：D 10 分钟都连不上，`not running QEMU locally: exit 69`。
- **审查**：PASS，有 nit。以下据协调者转述：
  - 新正则不会提前匹配；
  - `mark` 路径和原来的结构相同，没有新的竞争；
  - `monitor()` 不会让 gate 卡住，也不会掩盖 `TimeoutError`。
  - **M1**：个数断言没有测试，已并入。
    - `gate/m1/mutant.log` 可以核对：把个数断言去掉的变异，在 `74d3bffa` 上 `x86 linux self-test rc=0`，存活；在 `ac6b48c4` 上 `rc=1`，`AssertionError: count not checked`，被杀。
  - **nit**，记录下来、不修：
    - N1：socket 的路径是固定的。只有在同一个 checkout 上同时跑两个 gate 时才会冲突，这本来就不支持，而且只影响诊断。
    - N2：`settimeout` 在 `connect` 之后才设，无害。
    - N3：dump 的第一行带着 readline 的回显噪声。
- **门禁**（`rk3588-gates/xgup/gate/sum`，QEMU 在 `74d3bffa` 上跑）：

```
head 74d3bffa make X86=vmx test-x86-dm rc=0 time=254s [on-D-s1]
head 74d3bffa make test-x86-dm rc=0 time=440s [on-D-s0]
head 74d3bffa make X86=vmx test-x86-dm rc=0 time=268s [on-D-s1]
head 74d3bffa make test-x86-dm rc=0 time=420s [on-D-s0]
head 74d3bffa make X86=vmx test-x86-linux rc=0 time=181s [on-D-s1]
head 74d3bffa make test-x86-linux rc=0 time=334s [on-D-s0]
head 74d3bffa make X86=vmx test-x86-linux rc=0 time=178s [on-D-s1]
head 74d3bffa make test-x86-linux rc=0 time=325s [on-D-s0]
D slot 0 build/ sockets: 0
D slot 1 build/ sockets: 0
head 74d3bffa done
```

  - **结果**：8 次全部 rc=0，按 svm/vmx 成对并行（`pins.log`）。DM 4 次都是 `x86 DM PASS`；Linux 4 次都是 `x86 Linux PASS (SVM)` 或 `(VMX)`。
  - **stdout 的 diff**：和 xvmsix 门禁通过的同名运行比，把数字归一化、去掉构建命令行之后，8 次都为空。
  - 所有日志里都没有 `VM2 not up`。两个 slot 的 `build/` 里都没有留下 socket。
  - 「运行中用 `info status` 探测过 monitor，有回应」据协调者转述，日志里没有这条记录。
  - **二进制和镜像不变**：
    - `stub-sha.txt` 里的 svm `70b2e44c…`、vmx `c7275bde…`、pf `2711affc…`、pfsvm `95ef7597…`、arm64 `e7e4f105…`、rk3588 `28e6d9ee…`、DM `b4bfff70` / `f80916c7`，都和 xvmsix 门禁相同；
    - `pins.log` 里 32 条镜像校验全部 OK。
  - **`m1/sum`**：在 `ac6b48c4` 上 self-tests rc=0，check-commit-message rc=0。`local-sum` 也一样。
  - **CI**：GitHub CI 的 x86 job 只跑 `test-x86`，不跑这两个 gate。
- **已知缺口**：
  - 实际运行里没有碰到过被打断的那一行，能容忍这种情况只有自检证明。
  - 如果 printk 正好插在数字之前，仍然会超时，但这时会留下寄存器 dump。
  - N1–N3。

