# ARM vGIC：ICC_SGI1R 的 Aff3..Aff1 与 RS 不指向本 VM 的 vCPU 时不投递

## 背景与决定

guest 写 ICC_SGI1R_EL1 发 SGI，这个写入会被 trap 到 `vgic_sgi_trap`。寄存器的字段：
- TargetList [15:0]：一组 Aff0 的位图；
- Aff1 [23:16]、Aff2 [39:32]、Aff3 [55:48]：这组目标所在的上层亲和性；
- RS [47:44]：TargetList 第 n 位指的是 Aff0 = RS×16 + n；
- IRM [40]：置位时发给除自己以外的所有 PE，忽略其余字段。

我们的 vCPU 的 MPIDR 只有 Aff0（VMPIDR_EL2 = vCPU 号，TID3 转发的也是它），Aff3..Aff1 都是 0。`vgic_sgi_trap` 却只看
TargetList，忽略了 Aff3..Aff1 和 RS，所以发给 Aff1=1 等不存在的 CPU 的 SGI，照样投给了 vCPU0/1。
- Aff3..Aff1：KVM（`vgic_v3_dispatch_sgi`）用它们和 Aff0 拼出 MPIDR 去找 vCPU，找不到就跳过。
- RS：KVM 不读 RS。我们的 guest 读到的 ICC_CTLR_EL1.RSS 是 0，按规范 RS 此时是 RES0；即使按 RS 算，
  RS≠0 意味着 Aff0 ≥ 16，本 VM 也没有这样的 vCPU。所以 RS≠0 不投递，这一点比 KVM 严格，但结果合理。

Linux 的 SGI 目标来自设备树 cpu 节点的 `reg`（`cpu_logical_map`），不是 MPIDR。所有 guest 设备树里的 `reg`
都是 vCPU 号（`guest/qemu_virt.dts`、`guest/rk3588.dts`、DM 生成的 `devicemodel/arch/arm64/fdt.c`），所以
Linux 发出的 SGI 的 Aff1..Aff3 都是 0，门禁一直没碰到。这也是一个约束：以后的 guest 设备树如果照抄宿主的
cpu `reg`（比如 RK3588 的 0x100…），它的 IPI 会全部被丢弃（修复前是投错 vCPU）。

vgic_sgi.c 原来没有 host 测试。

决定（2026-12-12）：
- 非 IRM 的写入里，Aff3..Aff1 或 RS 只要不为 0，就不投递给任何 vCPU；
- 给 vgic_sgi.c 加 host 测试；
- psci 场景加一条端到端检查。

时间盒：半天。属于 epic HV-3。

## 设计

新增 `SGI1R_AFF_RS` 掩码，覆盖 Aff1、Aff2、RS、Aff3 四个字段。非 IRM 时它与写入值相与非 0，目标集就为空。
IRM 路径不变，照规范忽略这些字段。

设计模式：不引入新结构，只在现有的目标集解码里加一个分支。

## 验证

- host 测试 `tests/host/vgic_sgi_test.c`，在 ASan/UBSan 下跑：
  - 定向部分：发给兄弟 vCPU（kick + wake）、发给自己（flush，不 kick）、IRM（忽略亲和性字段）、Aff1/Aff2/Aff3/RS 各种
    不指向本 VM 的值、TargetList 中超出 vCPU 数的位、同一 pCPU 上的兄弟（只 wake 不 kick），以及
    `take` / `putback` / `clear` 的位运算。
  - 随机部分：20 万次写入，逐个 vCPU 核对新增的 pending 位、kick、wake、flush，和测试里独立写出的解码结果是否一致。
    其中约 1/8 的写入只在 TargetList 和 INTID 之外置一个随机位，逐位覆盖各亲和性字段和 RES0 位
    （评审发现：没有这一路时，掩码多带 RES0 位、或 Aff1 少一位的变异都能通过）。
- psci 场景：vCPU1 阻塞后，先发 Aff1=1 和 RS=1 两个 SGI 6（别处不发 SGI 6），vCPU1 必须仍处于阻塞且没收到
  SGI 6，然后才发真正的 SGI 5 唤醒它；场景结尾再查一次 SGI 6 从没被收到，迟到的错误投递也能发现。
  `test-qemu-psci` PASS；去掉新分支后 FAIL。
- host 变异，全部 FAIL：
  - 去掉亲和性检查；
  - Aff3 掩码移位错；
  - RS 掩码只有 3 位（这个变异暴露出测试原先只用了 RS=1，已补上 RS=8）；
  - IRM 包含自己；
  - 同一 pCPU 也 kick；
  - 不 wake；
  - `take` 多交出未使能的位；
  - INTID 高位丢失。

## 不做

- ICC_SGI0R_EL1（Group 0）和 ICC_ASGI1R_EL1 仍按 ICC_SGI1R 处理：本 VM 只有 Group 1 中断，Group 0 的取舍见
  [vgic-ds](2026-12-12-arm-vgic-ds.md)。
- VM 的 vCPU 数超过 16 时 RS 才有意义；现在每个 VM 只有 2 个 vCPU，RS 非 0 一律不投递。
