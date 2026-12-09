# DM-011：vUART 与控制台多路复用 —— 切片报告

> 日期：2026-12-02。Linear [H-157](https://linear.app/jamestam/issue/H-157)（批次 DM-Core 设备部分），并入 [H-249](https://linear.app/jamestam/issue/H-249)。
> 设计见 [spec](../superpowers/specs/2026-12-02-dm011-console-mux-design.md)，原理见 [devlog](../devlog/2026-12-02-dm011-console-mux.md)。

## 交付

| commit | 内容 |
|---|---|
| `75535bc` | shell 场景：VM1 已有 18 字节后再敲 300 字节，Ctrl-T 仍进 shell、`vm_list` 报丢 63、VM1 的 `[vm1] ` 整行；irqinj 与 s2perm 的检查接受前缀；`vuart_test`（丢弃计数、行缓冲与前缀、取得焦点吐出半行、清空）；生命周期测试数 `vuart_reset`；Linux gate 末尾断言无丢弃 |
| `3feb66f` | hypervisor：vUART 输入不停读、丢弃计数；非焦点 VM 的整行输出与前缀、`tx_lock`；`vuart_take_focus`；create / reset / destroy 清空；`vm_list` 列出丢弃数 |

## 验证

- `make test-qemu-shell`（修正 `%lu` 之后）：ALL PASS，“VM1 console input dropped: 63”、“[vm1] SVM: hello from VM1”。
- GREEN（最终 `3feb66f`）：`make host-test` 0（`vuart` 177 项）、`make test` 0（从零构建，32 项 ALL PASS；pause-fault 的
  quiescence FAIL 是预期的受控红；shell、irqinj、s2perm 场景都过了前缀）、`make test-linux` 3/3，每轮末尾 “DM-011: no console input dropped”，
  其余步骤（含 DM-003 重启、DM-009 双向 ping）照旧。

## 关卡①（设计评审）

**approve with changes**，1 个 blocker、3 个 major、4 个 minor，全部并入 spec（“关卡①修订”）后才开工：

1. blocker：前缀会打破 `run_irqinj_test.sh` 的整行匹配与 `check_s2perm_output.py` 的锚定正则（原 spec 说“其余不变”是错的）。**已改**两处并给 s2perm 自检加带前缀的样例。
2. major：吐出半行的时机必须在 `[hv] console:` 行之后、shell 退出之后（gate、irqinj、vspi 都锚定在那一行）。**已按此实现**。
3. major：TX 行缓冲的锁（每 vUART 一把 `tx_lock`、锁序 `tx_lock` → `print_lock`、焦点切换在新焦点 VM 的锁内翻转）；满行补换行。**已做**。
4. major：`vuart_reset` 不只 create，还要 reset（guest 重启）与 destroy（EMPTY 后不再被打中断），都在 `lc_lock` 内。**已做**，生命周期测试计数。
5–8. minor：丢弃时不发中断、删 `vuart_rx_has_room`、gate 末尾断言无丢弃；丢弃数在表后另起一行；预期丢弃数恰为 63、载荷避开 0x01 / 0x14、`vuart.c` 的 host 测试；记录后台行插进 `hv> ` 行的已有风险。**都已做**。

## 关卡②（`REVIEW.md`）

**approve with changes**（R2：中断上下文里的控制台仲裁、新锁、生命周期钩子），1 个 blocker、3 个 minor：

1. blocker（已确认）：hypervisor 的 `printk` 没有 `%lu`，丢弃数那行会原样打出 `%lu`，shell 场景会红；host 测试的 `printk` 桩用 `vsnprintf` 所以没发现。**已改**为 `%u`，`make test-qemu-shell` 复跑通过。
2. minor：`current-architecture.md` 的控制台时序与 `vuart.c` 头注释还是旧说法。**已改**。
3. minor：spec 的改动表函数名与丢弃数与代码不符。**已改**。
4. minor（未证实）：VM2 的重试循环每 5 s 重发约 90 字节，若 VM2 还没读，末尾的“无丢弃”断言可能偶发失败。三次 gate 都没有丢弃，暂不改。

审查确认：EL2 在关中断下运行（唯一开中断的窗口是调度器的空闲分支，不持 `tx_lock`），pCPU0 上不会自锁；锁序无反向路径；`console_focus` /
`shell_active` 的竞争最多让一个字节不带前缀直出，不丢数据；吐出时机符合修订 2；满行处理与 `\r` 丢弃；测试算术（63、45）；`vm_list` 格式不影响 gate 的行正则。

## 已知缺口

- 后台的一整行可能插进前台未完成的一行或 `hv> ` 提示符（ponytail，已记录）。
- 后台 VM 没有换行的尾巴要等它取得焦点才出来。
- 不做 vUART 的波特率 / FIFO 级别语义；输出前缀不可关。

## 度量

派发 subagent 2 次（关卡①、关卡②）；打回 0 次；gate 修复 1 次（`%lu`，关卡②发现、在完整 gate 之前修正）；Linux gate 共 3 次，全部通过（另有一次被中止的运行：发现 `%lu` 后停掉，未计入）。
