# x86 Linux gate（VMX）偶发失败：三种失败，两个在 hypervisor，一个在 harness

**结论**：这几次失败其实是三个不同的问题，只是都发生在 guest 内核切换 clocksource 前后，看起来像一个。

1. **guest 收不到最后一个字节**（失败 1）：问题在 vUART 的 16550 模型。Linux 的 8250 在内核往
   控制台打印时先把 IER 清零，打完再恢复。这期间到达的字节不会触发中断（`vuart_rx` 看到 ERBFI
   关着）。IER 恢复时模型没有补发中断，可真实的 16550 在 IER 打开、FIFO 里有数据时会立刻拉高中断线。
   于是这个字节停在环里，直到下一个字节进来才会被读走。gate 敲完一行就等回复，不会再有下一个字节。
2. **hypervisor 的一行插进了 VM0 一行的中间**（失败 3、4）：问题在 hypervisor 的控制台输出。焦点 VM
   的字节经 `console_putc` 直接送出，`printk` 只在一次调用内是原子的，所以 `VMX: launching ...` 这一行
   落在了 VM0 的 `GATE_44_EN` 和 `D:0` 之间，结束标记再也匹配不上。`vuart.c` 里原来就有一条
   `ponytail:` 注释记着这个限制。
3. **gate 自己吃掉了要等的那一行**（失败 2）：问题在 harness。`hyper-dm ... &` 在后台启动 VM2，
   launch printk 可能早于 VM0 打印结束标记出现，于是被 `cmd()` 的回复匹配一并消费掉（`cmd()` 再从
   输出里删掉它）。之后 `q.wait("VMX: launching VMID=3")` 只看还没消费的输出，等满 30 秒超时。这一处
   改 harness 就是根因修复：hypervisor 的输出完全正确，是匹配方式错了。这一条是推断：4f14435
   那次只留下了 gate 的摘要输出，没有完整串口记录；依据是超时时 VM2 已经起到 shell（launch 行
   早已打印），以及下面统计的 launch 行与结束标记之间的间隔。

## 现象

| # | 提交 | 失败点 | 日志 |
| --- | --- | --- | --- |
| 1 | develop e1e0b5f | 第二次启动的 VM2（带 input、I2C、GPIO）拿到焦点后的第一条命令 `busybox dmesg -n 1` 回显完整，换行没有回显，GATE_106_END 超时；超时前最后的输出是 VM2 内核在约 2.74 s 打印的 `clocksource: Switched to clocksource tsc` | `hv-artifacts/logs/vmx-linux-flake-497515d.log` |
| 2 | develop 4f14435 | VM2 的 shell 已经起来，runner 还在等 `VMX: launching VMID=3 entry=0x1000000`，超时 | `hv-artifacts/logs/vmx-linux-flake-5cfe134.log` |
| 3 | AMD MSI 分支（合入前） | 控制台上出现 `GATE_44_ENVMX: launching VMID=3 entry=0x1000000` / `D:0`，结束标记不匹配 | `hv-artifacts/h336/logs/r3/x86-linux-gate-vmx-flake.log` 第 1222 行 |

| 4 | intel-msi 分支（合入前） | 控制台上出现 `GATE_44_END:0VMX: launching VMID=3 entry=0x1000000`：launch 行落在 `0` 和 VM0 的 `\r\n` 之间，同 #3 | `hv-artifacts/archive/h337/logs/vmx-linux-try1-transcript.log` 第 1215 行 |

每次都在重跑时通过。

## 定位过程

1. **把三条路径分开看**。输入：harness 每 3 ms 写 4 字节 → QEMU 16550 → pCPU0 的 10 ms 轮询
   `console_rx_drain()` → 焦点 VM 的 `vuart_rx()` 环 → guest 8250 驱动读 RBR。输出：焦点 VM 写
   THR → `vuart_tx()` → `console_putc()` 逐字节直出；其他 VM 攒成整行后 `printk("[vmN] %s\n")`；
   hypervisor 自己的行走 `printk`。`print_lock` 只保证一次 `printk` 调用不被拆开，不保证它落在行首。
   harness：`Qemu.command()` 用 `^GATE_n_BEGIN\n(.*?)^GATE_n_END:(\d+)\n` 匹配回复，匹配到的部分从
   `pending` 中移走，之后的 `wait()` 只在剩下的部分里找。
2. **失败 1：一个字节停在环里**。回显停在命令末尾，说明换行之前的字节都被 guest 读到了，换行却
   没有。H-293 之后环有 4096 字节，不会因为满而丢。同一时刻 VM2 内核正在往控制台打印
   clocksource 两行。Linux 6.12 的 `serial8250_console_write()` 先读出 IER、调用
   `serial8250_clear_IER()` 清零，打印完再 `serial_port_out(port, UART_IER, ier)` 写回。`vuart_rx()`
   只在 IER.ERBFI 打开时发脉冲（vUART 的中断线是边沿，`virq_claim(..., false)`），`ns_write()` 写 IER
   时只在 ETBEI 由关变开时补 THRE 中断，ERBFI 由关变开时什么也不做；`vuart_rx()` 末尾的注释写的正是
   “no retroactive unmask delivery”。真实的 16550 中断是电平：IER 打开时 FIFO 里有数据就立刻拉高。
   于是换行恰好落在这一小段窗口里时就停在环里。只有下一个字节到达时才会再发脉冲，而 gate 正在等回复，
   不会再敲。窗口只有一次内核控制台打印那么长，所以很少命中；clocksource 切换是 shell 起来以后
   内核唯一会主动打印的消息，失败点都在它附近。
3. **定向复现**（`h338-repro.py`，临时脚本，没有提交）：VM1 后台循环往 `/dev/kmsg` 写 `<1>flood`，
   让内核几乎一直在打印控制台，harness 同时连续敲 `echo okN` 命令；命令超时、而且它的 BEGIN 标记
   根本没出现时记为“卡住”，再补一个换行。

   | hypervisor | 后端 | 结果 |
   | --- | --- | --- |
   | develop 8557765 | VMX（KVM） | 第 2 条命令卡住；补的换行同样卡住，之后 15 s 没有任何输入被读走 |
   | develop 8557765 | SVM（TCG） | 第 9 条命令卡住，同上 |
   | 修复后 | VMX | 40 条命令，0 条卡住 |
   | 修复后 | SVM | 20 条命令，0 条卡住 |

   SVM 一样会卡，只是 gate 里 VMX（KVM 下 guest 跑得快）更容易让换行和 clocksource 打印撞在一起。
4. **失败 3、4：行内插入**。焦点 VM 的字节直出，hypervisor 的整行 `printk` 可以出现在它任意一个字节
   之后。在 develop 8557765 上跑了 10 次 VMX Linux gate（全部通过），每次的串口记录里都有 116–130 处
   “别的源的一整行插在某一行中间”（多数是 `[vm1]`/`[vm0]` 启动日志插进焦点 VM 的提示符或回显，
   对 gate 无害）。GATE_44（后台启动 DM 那条命令）之后 launch 行的位置：4 次紧跟在 `GATE_44_END:0`
   这一行之后、提示符之前，1 次插在提示符中间（`~VMX: launching`），5 次在提示符之后。launch 行和
   结束标记几乎同时出现，再提前几个字节就会插进 `GATE_44_END:0` 这一行（失败 3、4）。
5. **失败 2：被 `cmd()` 吃掉**。launch 行再提前一点，就整行落在 BEGIN 和 END 之间：回复照样匹配，
   `cmd()` 把 launch 行当作 hypervisor 行删掉，随后的 `q.wait(launch)` 在剩余输出里永远找不到。
   失败 2 的尾部是 VM2 已经启动到 shell，正符合“launch 行早就打印过了”。这是匹配方式的问题，
   hypervisor 输出没有错，所以在 harness 里修。`tests/run_x86_dm_test.py` 有同样的写法，一起改。

```mermaid
sequenceDiagram
    participant H as gate harness
    participant D as console_rx_drain (pCPU0)
    participant U as VM2 vUART (16550 模型)
    participant K as VM2 内核 8250 console_write
    participant S as VM2 shell (n_tty)
    K->>U: 读 IER，写 IER=0
    H->>D: 命令最后的 '\n'
    D->>U: vuart_rx：入环，ERBFI 关着，不发中断
    K->>U: THR 写出 clocksource 一行
    K->>U: 写回 IER（ERBFI=1）
    Note over U: 修复前：没有脉冲，'\n' 一直留在环里
    U-->>S: 修复后：ERBFI 由关变开且环非空，补一次脉冲
    S->>U: 中断里读 IIR / RBR，读到 '\n'，命令开始执行
```

## 修复

- `hypervisor/dm/vuart.c`：16550 前端写 IER 时，ERBFI 由关变开且接收环非空，就发一次脉冲；PL011
  前端写 IMSC 时，RX/RT 由屏蔽变不屏蔽且环非空，同样发一次。两者都是真实 UART 的电平语义在边沿线
  上的等价做法：重新打开就补一个边沿，已经打开时不重复发。PL011 的 Linux 驱动在 console 写时不碰
  IMSC，ARM 这次没有出现问题，但节流/解除节流（`pl011_throttle_rx`）会走同一条路径，两个前端共用
  同一个后端语义，所以一起改。`ns_write()` 顺带改成单一出口（C-CU-02）。
- `hypervisor/lib/print.c`：在 `print_lock` 下记住控制台当前未结束的一行（256 字节）。一次 `printk`
  如果打印的是一整行（格式串以 `\n` 结尾、且不以 `\n` 开头），而当前行没结束，就先输出一个换行，
  把那半行标记为“被切断”；这一行的源（`console_putc` 或 shell 的续行 `printk`）下一次输出前，先把
  被切断的半行原样重写一遍。结果是每个源的每一行都完整地出现在一行里：
  `GATE_44_EN` / `VMX: launching ...` / `GATE_44_END:0`。连续几条整行只切一次，不会每行重写一次。
  shell 的提示符、回车（`"\n..."`）和退格 `"\b \b"` 不算整行，照旧接在当前行上。超过 256 字节的
  半行只切不重写（`ponytail:` 注释），gate 的标记行远短于此。焦点 VM 被复位时（`vuart_reset`，
  看门狗复位、重启、销毁）丢掉记着的这一行：它属于旧的 guest，不能写在新 guest 的第一行前面。
  这一条是第一轮修复后的整套 gate 里发现的：SVM Linux gate 在看门狗复位 VM1 之后的 `prompt()`
  超时。VM1 的提示符 `~ # ` 被 `[hv] vwdt: VM1 timed out twice - reset` 切断，VM1 重启后第一个
  字节前又把 `~ # ` 写了出来；harness 读到的一块恰好以这个 `~ # ` 结尾时，`prompt()` 的
  `^[^\n]*# $` 就匹配上了，命令在 guest 的 8250 驱动初始化（清 FIFO）之前敲进去，被清掉。在 13 次
  修复后的 gate 串口记录里，有 12 次出现了 `~ # early console in extract_kernel` 这样的重写。
- `tests/run_x86_linux_test.py`：新增 `dm_launch()`，先在本条命令产生的全部输出（`q.transcript`
  从发命令之前的位置起）里找 launch 行，找不到再等；GATE_44 和 x86 DM gate 都改用它。`cmd()` 的
  清理抽成 `guest_lines()`：除了删掉 hypervisor 行，还删掉“后面紧跟 hypervisor 行、再后面一行以它
  开头”的被切断半行，替代原来只对 launch 行做的拼接。
- 主机测试：`sbuf_test` 用原始字节和 `printk` 交错，验证切断、重写、shell 行编辑不受影响、超长半行；
  `vuart_test`（PL011、16550 各编一次）验证屏蔽期间到达的字节在解除屏蔽时恰好补一次中断，已经
  打开或环为空时不发。x86 parser self-test 固定 `guest_lines()` 的两种输入。

考虑过但没有采用的方案：

- **runner 端“等安静再敲”**：失败 1 的窗口是内核任意一次控制台打印，等安静只能降低概率；失败 2、3
  与敲键时机无关。
- **把焦点 VM 的输出也攒成整行**：提示符和回显没有换行，要么延迟交互，要么加定时刷新，而刷新后
  hypervisor 行仍会插在半行后面。
- **hypervisor 行延后到焦点 VM 换行后再出**：`printk` 是同步的，可能在中断上下文里；提示符后面的
  行可能永远等不到换行。
- **vUART 中断线改成电平**：要改 `virq` 的声明和两种 arch 的注入路径，范围远大于在两个使能位的
  上升沿补一次脉冲。

## 怎么验证

| 项目 | 结果 |
| --- | --- |
| 修复前 VMX Linux gate（develop 8557765） | 10/10 通过（本机这次没有复现完整失败，见上面的行内插入统计） |
| 第一轮修复后 VMX Linux gate（rebase 前） | 10/10 连续通过；“行内插入”从每次 116–130 处降为 0 |
| 第一轮修复后 SVM Linux gate | 3/3 通过；同样 0 处行内插入 |
| 最终修复后（rebase 到 840e35c） | VMX Linux gate 10/10 连续通过，SVM 3/3 通过；看门狗复位后不再出现被重写的旧提示符 |
| 定向复现 | 修复前 VMX、SVM 都卡住；修复后 VMX 40/40、SVM 20/20 |
| 第一轮修复后的整套 gate | SVM Linux gate 失败 1 次（上面的复位重写问题），其余通过；加上复位时丢弃后重新跑全部 |
| 主机测试变异 | 去掉 IER 补发、IMSC 补发、切断、重写、复位时丢弃（vuart 侧调用和 print 侧清空）、`guest_lines()` 的半行删除，各自都有用例失败 |

rebase 到 develop 840e35c 之后的整套 gate（host-test、ARM 与 x86 构建、`make test`、`make test-linux`、x86 SVM/VMX 的 test-x86、test-x86-dm、test-x86-linux）结果记在切片交接报告里。

## 怎么识别

- 命令回显完整、但 BEGIN 标记一直不出现，补敲一个换行后命令才执行：是使能位打开时没有补中断，
  先查 `ns_write()` / `vuart_write()` 是否还在使能位上升沿检查接收环。
- 控制台上一行中间出现 `[hv] `、`[vmN] ` 或 `VMX:/SVM: launching`：`print.c` 的整行判断没有覆盖
  这次的 `printk`（例如一行拆成了几次 `printk`，最后一次才带换行）。hypervisor 的行一律一次
  `printk` 打完，或者用 `\n` 开头表示接着当前行。
- 修复后控制台上会出现被切断的半行（例如单独一行 `GATE_44_EN`），紧接着是 hypervisor 的行和完整
  的那一行，这是预期的形状。
- 等 hypervisor 某一行时，先想清楚它会不会已经被前一个 `cmd()` 的回复匹配吃掉；后台启动的进程
  打印的行尤其如此（`dm_launch()`）。
