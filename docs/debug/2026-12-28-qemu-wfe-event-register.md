# QEMU 11.1.4：LDXR 之后被打断的 WFE 一直睡着

**结论**：
- QEMU 从 11.1.0 起让 A-profile 的 WFE 真的睡眠。它的 TCG 在异常返回时清掉独占监视器，却不置事件寄存器（Event Register）。guest 停在 `LDXR` 和 `WFE` 之间时被 EL2 打断，回来后的 WFE 就没有东西能唤醒。
- 这是 QEMU 的缺陷，不是 hypervisor 的。真实硬件没有这个问题。
- 门禁用的二进制加了两个补丁（见下）。**GitHub CI 的 QEMU 没有改，缺陷还在**：CI 上 arm64 场景偶尔静默，先按这一条查。

## 现象

实时 VM2 启动到一半没有输出，约 300 次启动出现一次（基线 1/302）。卡住的 vCPU 在 qspinlock 的等待循环 `LDXR` / `WFE` 里，锁早已释放。定位过程见[生命周期模型 spec](../superpowers/specs/2026-12-28-lifecycle-model.md) 的 B3-h。

```mermaid
sequenceDiagram
    participant G as guest vCPU（EL1）
    participant Q as QEMU 的 vCPU 状态
    participant H as EL2
    G->>Q: SEVL，WFE：事件寄存器 = 0
    G->>Q: LDXR：exclusive_addr = 锁
    Note over G,H: 物理中断
    H->>Q: ERET：exclusive_addr = -1
    alt 未打补丁
        G->>Q: WFE：没有独占、没有事件
        Note over G,Q: 睡眠；持锁者用普通的 store 释放，不发 SEV
    else 打了补丁：ERET 同时置事件寄存器
        G->>Q: WFE：消耗事件，立即返回
        G->>G: 重新 LDXR，看到新值
    end
```

## 架构怎么说

依据是 Arm 公开的伪代码（2026-03 版，A64 ISA XML 的镜像）；事件寄存器那一节（DDI 0487 D1.6.1，R_XRZRK）没有读到原文，引自 QEMU 上游的提交说明和 issue 4938。

| 事件 | 架构 | QEMU 11.1.4 |
|---|---|---|
| 异常返回 | `AArch64_ExceptionReturn()` 和 `AArch32_ExceptionReturn()` 都是先 `ClearExclusiveLocal()`，再 `SendEventLocal()` | 只清，不置 |
| 别的 PE 写了被监视的地址 | 清掉本 PE 的全局监视器，并置事件寄存器 | 没有全局监视器。独占期间 WFE 不睡，以此代替 |
| STXR 失败 | 通常因为全局监视器已被清掉，那时事件已置 | 只清，不置（issue 4938） |
| CLREX | 只清本地监视器；全局监视器还在，之后别的 PE 的写仍会送来事件 | 只清，之后的写不再送事件 |
| SEV、SEVL、事件流、WFET 超时 | 置事件或唤醒 | 已实现 |

QEMU 用“`exclusive_addr` 有效时 WFE 不睡”代替全局监视器。所以每个清掉它的地方都要置事件，否则丢一次唤醒。多一次唤醒是架构允许的。

## 补丁

都在 `remote-gate/`，按顺序打在 11.1.4 上：

1. `arm-stxr-event.patch`：上游提交 c8a979907993 原样（已进 11.1.5 和 11.2.0）。STXR / STREX 失败时置事件。
2. `arm-eret-clrex-event.patch`：我们的。异常返回（AArch64、v8 的 AArch32）和 CLREX 置事件。截至 2026-12-28，上游 master、11.2.0、11.1.5 都**没有**这一处，所以升到 11.1.5 仍要打它。没有向上游报告。

WFE 没有变成 NOP：没有事件时照样睡，下表最后三行检查这一点。

## 验证

小程序 `hv-artifacts/rk3588-gates/qemuwfe/test/`（`event.S`、`run.sh`），每项 3 次，表中是通过次数：

| 用例 | 9.2.4（WFE 是 NOP） | 11.1.4 | 打补丁 |
|---|---|---|---|
| 原来的 `wfe.S`（EL1，cortex-a72） | 3 | 0 | 3 |
| LDXR，ERET，WFE / WFET | 3 / 3 | 0 / 0 | 3 / 3 |
| STXR 失败，WFE / WFET | 3 / 3 | 0 / 0 | 3 / 3 |
| 没有 LDXR 的 STXR；STXP 失败；CLREX | 3；3；3 | 0；0；0 | 3；3；3 |
| AArch32：STREX 失败；异常返回；CLREX | 3；3；3 | 0；0；0 | 3；3；3 |
| 没有事件：WFET 要睡满 250 ms | 0 | 3 | 3 |
| STXR 成功之后：WFET 要睡满 250 ms | 0 | 3 | 3 |
| 没有事件：WFE 一直睡 | 0 | 3 | 3 |

反复拉起实时 VM2（`lifemodel/diag/` 的循环和放大窗口的延时，develop 0e15351a）：

| QEMU | 静默 / 启动 |
|---|---|
| 11.1.4，此前两次 | 3/41，3/112 |
| 11.1.4，本次 | 3/170 |
| 打补丁 | **0/779** |

门禁（develop 0e15351a，打补丁的二进制）：

| 目标 | 结果 | 用时 | 原二进制 |
|---|---|---|---|
| `make test` | 通过 | 1033 s | 868–1069 s（12-27 起 8 次，代码版本不同） |
| `make test-linux` | 6 次里 5 次通过 | 414–425 s | 同一代码 414 s |

- `make test` 只跑了一次，没有在同一棵树上做新旧对比；1033 s 在原来的范围里，但比最近四次（868–925 s）慢。
- 失败的一次（`runs/linux-new1.d/`）没有 VM 卡住。VM2 的内核打印了一行 `hrtimer: interrupt took 15761328 ns`，插在 `head -n1` 的回答前面，`run_linux_xvm_test.py` 的 `assert hvc3 == "hvc-echo-ok"` 要求逐字相等。该收到的 `hvc-echo-ok` 就在下一行。
- 这行打印在以前的 QEMU 上也让 `test-linux` 失败过（12-23，`dmre/gate/lin-2.log`），`sched_picks` 因此已经容忍它，这处断言没有。应在测试里修，本记录没有改。
- 补丁是否让它更常见，**没有定论**：留有控制台的运行里，打补丁的 5 次有 1 次，原二进制 30 次有 2 次（0.5 ms、0.7 ms）。那 15.8 ms 从哪里来没有查。

## 二进制

| | sha256 前 8 位 | 目录（D 的 `rootfs/opt/`） |
|---|---|---|
| 原来的 | bc8c25a5 | `qemu-11.1.4-faultbus` |
| 打补丁的 | 17eed773 | `qemu-11.1.4-wfe`（x86_64 仍是 20d535f8） |

- 构建：D 的 rootfs 做成容器，源码、x86 补丁、configure 参数和路径都与原来相同（`qemuwfe/build/build.sh`）。
- 同一套步骤不打 arm 补丁，得到的是 dbb894ad，不是 bc8c25a5。大小不同的符号只有 `disas_*` 译码函数和内联了它们的 `thumb_tr_translate_insn`：`decodetree.py` 的输出每次运行顺序不同（固定 `PYTHONHASHSEED` 就一致）。打补丁前后，大小不同的符号只有补丁碰到的函数，和调用 `trans_CLREX` 的 `disas_a64`。
- 切换和退回用 `qemuwfe/swap-qemu.sh to-new` / `to-old`：只改 `opt/qemu` 这个链接，先查 hash，有门禁任务在跑就拒绝。
