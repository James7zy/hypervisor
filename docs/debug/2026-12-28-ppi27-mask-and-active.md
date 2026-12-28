# vGIC：PPI 27 的使能会丢，ICACTIVER0 停不掉它

[spec 与分诊](../superpowers/specs/2026-12-28-irq-lifecycle-leftovers.md)。修复：9a6b506a（P1）、24cfb9b2（P2）。

vtimer 的 PPI 27 不走待决集合：它只在 LR0，屏蔽另记一份。前几片给待决集合定下的规则因此没有覆盖它。

## P1：别的 vCPU 的使能会丢

是否屏蔽记在两处：vCPU 的标志 `timer_ppi_masked`，和它所在 pCPU 的物理使能位。vCPU 0 写 vCPU 1 帧的 `ISENABLER0` 时改这两处，vCPU 1 的 pCPU 同时可能正在套用旧标志，两边没有共同的锁。

| 套用方 | develop 的结果 | 何时恢复 |
|---|---|---|
| 切入（`vgic_restore`） | 标志是使能，物理是关 | 下次切入；独占 pCPU 的 vCPU 没有下次 |
| 中断处理的屏蔽分支 | 使能落在读标志之后：**标志也被写回屏蔽** | guest 再写一次使能 |

```mermaid
sequenceDiagram
    participant E as vCPU 0：写 vCPU 1 帧的 ISENABLER0
    participant H as vCPU 1 的 pCPU：中断处理
    participant R as 物理 redistributor
    R->>H: PPI 27
    H->>H: 读标志：屏蔽
    E->>E: 标志 = 使能，dsb ish（新加）
    E->>R: 打开 PPI 27
    alt 修复前
        H->>H: 标志 = 屏蔽，盖掉 vCPU 0 的写
        H->>R: 关掉 PPI 27
        Note over H,R: 时钟不再来
    else 修复后：vgic_vtimer_apply
        H->>R: 关掉 PPI 27，dsb sy
        H->>H: 再读标志：使能
        H->>R: 打开 PPI 27
    end
```

标志属于 guest，切入和屏蔽分支只读不写。使能方“写标志，屏障，开物理”，套用方“关物理，屏障，再读标志”：套用方若仍读到旧标志，对方的“开”就在“关”之后。

**没有全堵上**：VENG1 未开的分支仍直接把标志写成屏蔽，可能盖掉同时到来的跨帧使能。目标 vCPU 的 group 1 还关着时，使能仍会丢（读，未复现），见 spec 的后续 2。
2026-12-28 补：那个分支已删，标志只跟随 guest 的使能位（[group 1 关着时的时钟](../superpowers/specs/2026-12-28-vtimer-group-off.md)）。

## P2：ICACTIVER0 停不掉 vtimer

`GICR_ICACTIVER0` 只清 LR1–LR3，LR0 和物理 PPI 27 都停在 Active，电平再高也不触发。

- **复现**：QEMU 的 `vtimer` 用例，处理函数写 `ICACTIVER0`、不写 DIR，下一次时钟不来；修复前 10 次都失败，修复后 10 次都通过。
- **推断**：Linux 在时钟中断里 panic 再进 kdump 会走到。`machine_kexec_mask_interrupts` 写 ICACTIVER 成功后就不再 EOI。没有跑过真实的 kdump。

修复：写自己的帧时清掉 LR0 的 Active，HW 链接的再停用物理 PPI。

## 教训

- 一个状态存两份、两边都能写时，先定谁是主人。套用的一方只读主人那份，写完自己那份再读一次。
- 给一类中断定规则时，列出不走这条路的例外（这里是 LR0），逐条再问一遍。
- P1 要用钩子停在固定的位置才能稳定复现。只停在“关物理之前”，看不到标志被写回去的那一种；还要停在“读标志之后”。
- 随机测试不是证据：26 个变异在 `vgic_fuzz_test` 下全部通过，靠的是定向用例。
