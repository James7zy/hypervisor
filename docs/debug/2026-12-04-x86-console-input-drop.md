# x86 Linux gate 偶发丢输入字节：一次 drain 的积压超过 vUART 接收环

**结论**：问题在 hypervisor，不在 guest，也不在 gate 的打字节奏。x86 的 console 接收是 pCPU0 上 10 ms 一次的定时轮询（`uart_16550.c`）。在 TCG 下这次轮询经常迟到，QEMU 又会在 drain 读 RBR 的同时给 FIFO 补字节，所以一次 `console_rx_drain()` 会把两次轮询之间敲进来的字节全部塞进焦点 VM 的 vUART 接收环，guest 来不及读走任何一个。环原来只有 255 字节，放不下 gate 一行约 560 字节的命令。drain 迟到得足够多时，多出来的字节在 `vuart_rx()` 里被丢掉，只记进计数，而 x86 gate 从不检查这个计数，所以从外面看是静默丢失。修复：接收环加大到 4096（可用 4095），能装下 gate 一次敲的整行；x86 gate 末尾加上和 ARM 一样的“没有丢 console 输入”断言；harness 的 `send()` 断言一次写入不超过环的容量。

## 现象

2026-12-04，`make test-x86-linux` 在 `tests/run_x86_linux_test.py:622` 失败过一次。焦点切到 VM2 后，gate 敲入约 560 字节的 `INPUT_SYSFS` 命令，其中丢了连续两个字节 `d;`：

```
cat: can't open '/sys/class/input/event0/device/capabilities/le'
cat: can't open 'rc=0'
```

`led; rc=$?` 变成了 `le rc=$?`，所以 `rc=0` 也被当成了 cat 的参数。END 标记照样到达，因为 `$rc` 没有赋值，按 0 打印。紧接着重跑两次都通过。

## 定位过程

1. **输入路径**：QEMU `-serial stdio`（stdin 是管道）→ 物理 16550 → `console_rx_drain()`（x86 下由 pCPU0 上 10 ms 一次的 `hv_timer` 调用）→ 焦点 VM 的 `vuart_rx()` 环（当时 256 槽、可用 255）→ guest 8250 驱动通过 RBR 逐字节读出 → tty → ash。
2. **排除其他环节**：
   - QEMU 的 16550 按 `serial_can_receive()` 控制从 chardev 取数，FIFO 满了就不再读管道，物理侧不会溢出。
   - guest 的 8250 驱动只在端口 startup / shutdown 时写 FCR 清 RX（`serial8250_clear_fifos`），shell 运行期间不会发生。
   - 丢的是 ASCII 字符，busybox lineedit 和 n_tty 不会吞掉它们。
   - SVM 的 IOPM 拦截全部端口，没有哪个 VM 能直接读物理 COM1。
3. **测量**（临时插桩，没有提交，补丁在 `hv-artifacts/h293/instrumentation.patch`）：记录每次 drain 取到的最大字节数和每个 VM 接收环的最高水位，在 `vm_list` 中打印。在 develop 63044c3 上跑了一次**通过**的 x86 Linux gate：

   ```
   H293DBG drain max 124 ticks 23443 bytes 25768 hwm 6 53 124
   ```

   单次 drain 最多取到 124 字节，VM2 的环最高到了 124/255。按 harness 每 3 ms 写 4 字节估算，这相当于轮询迟到了约 100 ms。一次通过的运行已经用掉了接近一半的环，迟到再多一倍，一行命令就会溢出。溢出点由 drain 迟到多久决定，和 guest 读得快不快无关。这正是“偶发、依赖主机负载、重跑就过”的特征。
4. **为什么 ARM 没有遇到**：ARM 的 drain 由 PL011 中断驱动，延迟很小，积压一般只有十几个字节。ARM gate 末尾有 `DM-011: no console input dropped` 断言，真的丢了也会报出来。x86 没有这个断言。

```mermaid
sequenceDiagram
    participant H as gate harness
    participant Q as QEMU 16550 / chardev
    participant D as console_rx_drain (pCPU0, 10 ms 轮询)
    participant R as VM2 vUART 环
    participant G as VM2 8250 驱动 (pCPU5)
    H->>Q: 每 3 ms 写 4 字节，整行约 560 字节
    Note over D: 轮询迟到约 100 ms 以上
    D->>Q: 读 LSR/RBR 直到读空（QEMU 边读边补）
    D->>R: 一次压入积压的全部字节
    Note over R: 修复前：超过 255 字节就丢弃并计数（无人检查）
    G->>R: 中断后逐字节读 RBR，此时已经晚了
```

## 修复

- `hypervisor/dm/vuart.c`：`VUART_RX_FIFO` 从 256 改为 4096，注释写清楚环的深度按什么定：一次 drain 可能把整行一起交给 VM。gate 最长的一行约 700 字节，而且每行都要等到回复才会敲下一行，所以环的深度决定了会不会丢，drain 什么时候跑、guest 读得多快都不影响。
- 满环时仍然丢弃并计数，H-249 的约束保持不变：不读输入的 VM 不能卡住 Ctrl-T。
- `tests/run_x86_linux_test.py`：末尾的 `vm_list` 里不能出现 `console input dropped`，并打印 `DM-011/AMD: no console input dropped`。
- `tests/run_linux_xvm_test.py`：`Qemu.send()` 断言一次写入少于 4096 字节，把“一行装得进环”这个前提固定下来。
- 主机测试 `tests/host/vuart_test.c`（PL011 和 16550 两种前端都编译）：guest 一个字节都不读时，一次压入 700 字节，要求零丢失且顺序不变。旧的 255 槽环下这个用例失败。溢出用例改为 4140 字节，丢 45 字节。`tests/run_shell_test.sh` 的溢出量相应改为 4140 字节（仍然丢 63 字节）。

考虑过但没有采用的方案：

- **反压**：环满时 drain 停止读物理 UART。x86 是轮询，这样做本身可行；但 ARM 的 PL011 RX 中断是电平触发，不读空就会形成中断风暴，需要额外加屏蔽和恢复的通路。另外，一个从不读输入的 VM 会让 Ctrl-T 卡在后面，又得加超时。改动远大于加大环，而 gate 每次只敲一行，加大环已经能保证不丢。
- **放慢 harness 打字**：drain 迟到的时候，积压的字节照样一次进环，放慢只能降低概率。

## 怎么识别

- 现象是 guest 收到的命令中间缺了一段连续字节，而 BEGIN/END 标记都正常到达：先看 hypervisor shell `vm_list` 末尾有没有 `VMn console input dropped: N`。
- 现在 x86 和 ARM 的 Linux gate 在出现这一行时都会失败。若以后需要一次敲超过 4 KiB 的输入，要么分批敲并等回复，要么同时加大 `VUART_RX_FIFO`。`send()` 的断言会先拦下来。
- 真机上仍然有一个已知限制（`uart_16550.c` 中的 shortcut）：16 字节的硬件 FIFO 以 100 Hz 轮询，输入超过约 1600 字节/秒（例如以 115200 波特粘贴）时会在硬件层溢出。这和本问题无关。
