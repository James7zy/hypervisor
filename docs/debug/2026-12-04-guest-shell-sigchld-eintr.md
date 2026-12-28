# Linux gate 偶发丢 END 标记：PID 1 的 ash 被 SIGCHLD 打断 write

**结论**：不是 hypervisor 的问题，也不是 pl011 / vUART 丢字节。VM 里的 shell 是 PID 1 的 busybox ash，它捕获 SIGCHLD 时不带 `SA_RESTART`。它的子进程如果恰好在它 `printf` 标记行时退出，`write()` 返回 `EINTR`，glibc 丢掉这一行，ash 不报错，接着打印提示符。修复在 gate 脚本：子进程先用 `wait` 收掉，再打印 END 标记。

## 现象

一次 `make test-linux` 在 VM2 的 `pkill -f 'while :; do :; done'` 一步超时，同一棵树重跑通过。串口上是：

```
GATE_87_BEGIN
vm2:~ #
```

`GATE_87_END:0` 没有出现，提示符却紧接着出来了。x86 的 `test-x86-dm` 曾经有一次类似现象：hvc0 回显到了，END 标记没到。

## 定位过程

1. **已知前提**：
   - hypervisor 的 vUART TX（`vuart_tx`）不丢字节；
   - VM 的 shell 是 PID 1（`guest/initramfs-init.sh` 最后 `exec /bin/sh`），没有被杀；
   - 被 pkill 的两个 spinner 是 `( ... &)` 两次 fork 出来的孤儿，父进程是这个 PID 1。
2. **复现脚本**：复用 `tests/run_linux_xvm_test.py` 的 `Qemu` 类，启动到 VM2 的 shell，每种变体循环 80 次“起 spinner → `sleep 0.1` → pkill → `printf`”。每次 `printf` 后检查它的退出码：ash 把 `ferror(stdout)` 并进内建命令的返回值，非零就说明 write 在 guest 里失败。主机侧统计串口实际收到的行，两边对照。一次 QEMU 运行的结果：

   | 变体 | 丢行 | printf 返回非零 |
   | --- | --- | --- |
   | V0 没有子进程 | 0/80 | 无 |
   | V1 gate 原样：孤儿 spinner，pkill | 9/80 | 正是这 9 行 |
   | V2 孤儿 spinner 一直活着，不 pkill | 0/80 | 无 |
   | V3 ash 自己的后台作业，pkill，不 wait | 1/80 | 正是这 1 行 |
   | V4 spinner 的父进程是另一个常驻 shell | 0/80 | 无 |
   | V5 ash 的后台作业，pkill 后 `wait` | 0/80 | 无 |

   丢掉的每一行都是 printf 自己报了写错误的那一行，所以字节没有进 tty，更没有到 pl011 驱动和 hypervisor。只有 **ash 的子进程在异步退出**时才丢（V1、V3）；子进程不退出（V2），或者退出时 SIGCHLD 发给别的进程（V4），都不丢。是不是孤儿无关紧要（V3 也丢）。
3. **源码印证**：
   - busybox `shell/ash.c` 的 `setsignal()` 写死 `act.sa_flags = 0; //TODO: why not SA_RESTART?`。SIGCHLD 总是被捕获。
   - Linux `drivers/tty/n_tty.c` 的 `n_tty_write()` 进循环先查 `signal_pending(current)`，有信号就返回 `-ERESTARTSYS`。没有 `SA_RESTART`，用户态看到的就是 `EINTR`，一个字节也没写。
   - guest 的 busybox 静态链接 glibc。`new_do_write()` 写失败后照样把缓冲区指针复位，这一行就丢了。ash 的 `evalbltin()` 随后 `clearerr(stdout)`，下一次写（提示符）正常。
4. **为什么偶发**：信号要恰好落在 write 系统调用入口到 `n_tty_write` 检查之间。原生机器上这个窗口只有几微秒。在 TCG 下，vCPU 线程随时可能被 host 调度走，hypervisor 也会切换 vCPU，于是另一个 vCPU 上被 SIGTERM 的 spinner 有机会正好在这段时间里退出。

```mermaid
sequenceDiagram
    participant H as gate 脚本
    participant A as ash (PID 1, vCPU0)
    participant P as pkill
    participant S as spinner (vCPU1)
    H->>A: printf BEGIN; pkill ...; printf END
    A->>A: printf BEGIN（成功）
    A->>P: fork/exec，waitpid 等它
    P->>S: SIGTERM
    P-->>A: 退出，被 waitpid 收走
    A->>A: write("GATE_n_END:0\n") 进入内核
    S-->>A: 退出 → SIGCHLD 发给父进程 PID 1
    A->>A: n_tty_write 看到 signal_pending → EINTR，glibc 丢掉这一行
    A->>H: 提示符 "vm2:~ # "（END 没有了，gate 超时）
```

## 修复

规则：**gate 命令里，PID 1 shell 的子进程要在 END 标记之前用 `wait` 收掉**，不能让它们在 shell 写标记时异步退出。

- spinner 改成 ash 自己的后台作业（`taskset $c sh -c '...' & done`），pkill 后 `wait`：
  - `tests/run_linux_xvm_test.py`：普通 VM2 和实时 VM2 各一处；
  - `tests/run_x86_linux_test.py`：实时 VM2 一处。
  孤儿没法 `wait`，所以不再两次 fork。
- hvc0 回显的 `(sleep 1; echo ... > /dev/hvc0) &` 在 `head` 之后加 `wait $!`：ARM 三处，`run_x86_linux_test.py` 一处，`run_x86_dm_test.py` 两处。x86 那次“回显到了、END 没到”就是这个子 shell 在 END 前后退出。
- x86 非实时 VM2 的 spinner 由关机结束，中途不 pkill，不受影响，保持不变。

## 没有处理的同类风险

下面这些孤儿按定时器自己退出。退出时 ash 一般阻塞在前台的 `sleep` 里（`waitpid` 对 `EINTR` 会重试），所以风险低，但不是零：

- `(timeout 4 cat ... &)`，后面 `sleep 4` 留了约 1 s 余量；
- `(timeout 30 /vinput dump ... &)`、`(/vgpio ... 30 &)`；
- Service VM 里 `killall -TERM hyper-dm; sleep 2`，DM 若 2 s 内没退出也会撞上。

如果再出现“BEGIN 到了、END 没到、提示符紧跟其后”，先查那一刻 shell 有没有子进程在退出。

## 复现手段

复现脚本没有提交，思路见上文第 2 步：在 VM2 的 shell 里循环，用 `printf ... || echo "$i" >> /tmp/lost` 记录 guest 侧的写失败，再和串口收到的行对照。这个办法同样能把 guest 丢字节和 hypervisor 丢字节分开。

## 2026-12-28 补：标记行自己重试

`X86=svm test-x86-linux` 在同一条命令上又丢了两次 END（两棵不同的代码树，重跑都通过）。这次的子进程是 `busybox timeout` 的监视进程：它每秒看一次目标是否还在，目标结束后最多再活 1 s，成为 PID 1 的孤儿后没法 `wait`。逐处 `wait` 堵不完，所以改在公共处：

- `run_linux_xvm_test.py` 的 `typed()` 把两个标记写成 `until printf ...; do :; done`。`printf` 的返回值就是写失败的依据（见上文第 2 步）。
- host 上用镜像里的 busybox（pty，ash 收养孤儿）对比：原写法 345600 条命令丢 17 次回复；新写法同样条数，标记 0 丢失，13 次只丢了提示符，脚本不等它。给 ash 的 SIGCHLD 加上 `SA_RESTART` 重编，同样条数 0 丢失。
- 副作用：信号打在回车那一次写上时，stdout 的错误标志留到下一个 `printf`，BEGIN 已经到了还会再打一次，精确比较回复的用例会误报（34.56 万条里 8 次）。`reply_pattern()` 跳过重复的 BEGIN，再跑同样条数为 0。
- 命令行变长 36 字节，`typed()` 检查总长不超过 ash 行编辑的 1024。

没有覆盖：命令自己的 `echo` 仍可能这样丢。彻底的办法是下次重做镜像时改 `ash.c` 的 `sa_flags`，还没有做。两次门禁失败与此同因，是按现象和 guest 的 UART 计数推断的，没有在 guest 里抓到那次 write。
