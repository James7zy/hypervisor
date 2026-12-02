# DM-011：vUART 与控制台多路复用（并入 H-249）

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-dm011-console-mux.md)，设计见
> [spec](../superpowers/specs/2026-12-02-dm011-console-mux-design.md)。

## 做了什么

- **输入永不停**：`console_rx_drain` 总是读空物理 FIFO；焦点 VM 的 256 字节环满时丢弃并计数，不发中断。以前为了不丢字节在
  环满时停读，焦点停在不读输入的 VM 上时，Ctrl-T 永远读不到，控制台与 EL2 shell 一起卡死（H-249）。
- **输出不交错**：焦点 VM 的字节照旧直出；其他 VM 的输出攒成整行，以 `[vmN] ` 开头一次 `printk`。VM 取得焦点时先吐出它攒着的半行。
- **清空**：VM create / reset / destroy 时清空它的 vUART（环、中断掩码与状态、半行）——guest 重启后不会读到旧输入，EMPTY 的 VM 不会被打中断。
- `vm_list` 表后列出各 VM 丢弃的输入字节数。

## 怎么用

```
hv> vm_console 1            # 焦点给 VM1；它攒着的半行立刻出来
...                          # VM0 的输出此时以 "[vm0] " 开头整行出现
Ctrl-T                       # 回到 EL2 shell（总能读到，哪怕 VM1 不读输入）
hv> vm_list
  ID  pCPUs  STATE   CONSOLE
   0    0-1  on
   1    2-3  on      *
  VM1 console input dropped: 63
```

```mermaid
stateDiagram-v2
    [*] --> 前台: id == console_focus 且 shell 不在前台
    前台 --> 后台: Ctrl-T 进 shell，或 vm_console 切走
    后台 --> 前台: vm_console N / 退出 shell（先吐出半行）
    前台: 字节直出
    后台: 攒行，"[vmN] " + 整行；满 127 字节也出
```

## 怎么排查

- 看到 `VMn console input dropped: N`：往一个没在读输入的 VM 里敲了字（或者敲得比 guest 读得快）。
- 后台 VM 的最后一行没出现：它还没打换行，切焦点过去就会出来。
- 测试里按行匹配 VM 输出的（`grep -x`、锚定正则）要允许可选的 `^\[vm[0-9]+\] ` 前缀（irqinj、s2perm 已改）。
- ponytail：后台的一整行可能插进前台还没打完的一行（或 `hv> ` 提示符）中间；需要时让后台行等前台的换行。
