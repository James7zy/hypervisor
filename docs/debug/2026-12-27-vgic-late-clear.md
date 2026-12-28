# vGIC：清除之后仍投递，以及被旧清除吃掉的新中断

[spec 与完整的路径表](../superpowers/specs/2026-12-27-vgic-late-clear.md)。修复：45ba12ac；整理转交路径：d3a0f37e。

## 现象

`vgic_race_test` 偶尔报 “delivered after its clear”：guest 写 ICPENDR 清掉的 SPI，在它返回、目标 vCPU 又接过 kick 之后，仍被应答。留下的失败有两次：
- 修复前代码，316 次长跑里 1 次：SPI 62（`vitsrace/red/long/red-long.fails`）；
- 中间版本，500 次里 1 次：种子 702190，SPI 53（`vitsrace/green/long2`）。

当时的最终代码 2500 次没有再出现。

## 怎样查到的

1. 不靠多跑，先列出每条搬动待决位的路径，问同一个问题：ICPENDR 的两步（记 `lr_clr`、清集合）之间，旧副本能躲到哪里。
2. 答案都指向同一处：按记录丢掉一份副本时，记录也被取走，第二份副本就没人管了。
3. 用锁钩子和分步线程把每种交错固定成定向用例，develop 上每次都失败。
4. 再给测试的锁加随机延时，在 develop 上重现随机失败：每 40 次锁延时，400 次里 1 次；每 10 次锁延时，700 次里 3 次。另一次带跟踪的失败与 E2 相符（`vgicclear/arch/e2-random.trace`；两次 flush 手里各是哪一份，由代码推出）。

## 原因

| # | 交错 | 后果 |
|---|---|---|
| E1 | vCPU 下线时，同一 SPI 在 LR 和自己集合里各有一份。LR 那份取走记录，集合那份被转交给集合已经清过的 vCPU | 清除之后仍投递 |
| E2 | flush 手里有被挤出的一份，设备又 raise 一次，然后清除开始。flush 取走记录，下一次 flush 取走新的一份 | 同上 |
| E3 | 同 E2，SGI（GICR_ICPENDR0） | 同上 |
| E4 | 3 个 vCPU：目标的 flush 先取走记录，另一个 vCPU 的 CPU_OFF 再把副本转交过来 | 同上 |
| L1 | 清除之后的新 SPI，经 CPU_OFF 转交给还没接 kick 的 vCPU；它先 flush，再接 kick，被旧记录清掉 | 丢中断 |

E1 由上一片的 00b4eec2 引入，其余在它之前就有。

```mermaid
sequenceDiagram
    participant D as 设备（任意 pCPU）
    participant V as vCPU 1 的 pCPU
    participant G as vCPU 0：写 ICPENDR
    V->>V: flush F1：SPI 36 被挤出，副本 A 在手里
    D->>V: 第二次 raise 完成：副本 B 进 vCPU 1 的集合
    G->>V: 记 lr_clr[36]
    V->>V: F1 放回 A：看到记录，丢掉 A
    Note over V: 修复前：记录也被取走<br/>修复后：记录留着
    V->>V: flush F2（修复前）：B 进 LR
    G->>V: 清集合（修复前：B 已不在，落空）
    G->>V: kick
    Note over V: 修复前：没有记录，B 送达<br/>修复后：F2 不取 B，清集合清掉它
```

## 修复

- 搬动副本的一方只看记录，不取走；记录由所属 pCPU 执行、由新的 raise 撤回，或由 `vgic_init` 清空。
- flush 不取记录未执行的 SPI，等执行之后的那次 flush（L1）。
- `vgic_init` 在 `vgic_lock` 内清空记录：否则 CPU_ON 的 load 能落在记录和清集合之间，把旧 SPI 放进 LR。
- 评审又找到两处：vCPU 在接 kick 之前自己下线，会按旧记录丢掉转交来的新 SPI；vCPU 经 CPU_SUSPEND 阻塞时，flush 留下的 SPI 不会唤醒它。所以 `vgic_cpu_off` 和 `vcpu_arch_block` 都先执行记录。

CPU_OFF 里还剩一个很窄的丢中断窗口，见 spec 的“已知缺口”1。

## 那两次失败是哪一种

不能断定。日志没有记改路由的窗口。SPI 53 能由 E1、E2 或测试误判解释；SPI 62 能由 E2 或测试误判解释。

测试模型有两处误判，已改：
- 改路由手里的副本越过并发的清除是允许的，但测试只认最近结束的一次改路由：还没返回的，或后面又有一次的，会误报；
  2026-12-28 补：已不允许，测试也不再放过：改路由整跳在 `vgic_lock` 内，见[SPI 转交的缺口](../superpowers/specs/2026-12-28-spi-handover-gaps.md)；
- 直通线在 EL2 投递期间换了绑定，新属主的那次发送记账晚于应答，会误报。

## 教训

- 一位“有清除待执行”的记录管的是所有旧副本，不是一份：谁先用到谁取走，就漏掉其余的。
- 让记录活得更久，就要重查每个假定它很快消失的地方：下线、阻塞、load。
- 随机测试报了一次又不再出现，不等于修好。先补上日志缺的信息，再用延时放大窗口。
