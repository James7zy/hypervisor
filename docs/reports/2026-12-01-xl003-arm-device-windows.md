# XL-003/ARM：设备窗口按 VM 授权 —— 切片报告

> 日期：2026-12-01。Linear [H-220](https://linear.app/jamestam/issue/H-220)（父票 XL-003 / H-124）。
> 批次 HV-Isolation-MultiArch（时间盒至 2026-12-21）。设计见
> [spec](../superpowers/specs/2026-12-01-xl003-arm-device-windows-design.md)，用法与原理见
> [devlog](../devlog/2026-12-01-xl003-arm-device-windows.md)。

## 交付

| commit | 内容 |
|---|---|
| `015fe2c` | host 用例（窗口叶子、非法/重叠窗口、self-check、MEM_REGION 源限定）；s2bounds probe 3；s2perm fixture 按窗口检查 |
| `05f7a48` | `vm_config.dev_win[]`；`stage2_build()` 只映射授权窗口；窗口校验；GICR 编译期断言 |
| `d7c56d5` | MEM_REGION 源区间限定在调用者配置的 RAM 内（取代 HV-039 的 io_req 特判） |

- 修复前：0–1 GiB 设备区（除 GIC、PL011 两个陷入窗口）恒等映射给每个 VM，任一 guest 都能
  直接驱动任一物理设备。
- 修复后：只映射配置授权的窗口；其余地址 fault（Service VM park，用户 VM 转发给 DM）。
  今天没有 VM 需要窗口；survivor profile 给两个 VM 各一页 virtio-mmio，供跨 VM 负例使用。

## 验证

- RED（测试提交，旧实现）：`stage2_build` host 测试 3096 条断言失败；s2bounds probe 3
  `FAIL: forbidden 'SVM: s2bounds SURVIVED' found`（VM0 读到了 VM1 的窗口）。
- 最终提交 `d7c56d5` 上：
  - `make host-test`：全部通过（hypercall 137、stage2_build Linux 10658 / SVM 14519 条，0 失败）。
  - `make test`：rc=0，29 组 `ALL PASS`。probe 3：`SVM: s2bounds vm0 own device window ok`、
    `[hv] s2 fault: vCPU0 ipa=0xa001000 fsc=0x7 ec=0x24`，VM1 跑完，无 SURVIVED。
    `test-qemu-pause-fault` 的 `service reported quiescence FAIL` 是 HV-004 T3 受控红，历轮都有。
  - `make test-linux`：`Linux XVM PASS`（survivor timers 前进，console PASS）。

## 关卡② 评审

第一次评审 **BLOCK**，打回 1 次（计入 2-strike 护栏，未触发）：

1. 阻塞：HV-039 把“MEM_REGION 可把调用者的设备页转给别的 VM”留给本片，但本片没有处理。
   **已修**：源区间限定在调用者配置的 RAM 内（`d7c56d5`），并补用例。
2. 同一 VM 的窗口重叠时会在映射到一半时才失败，与“不装任何映射”不符。**已修**：校验里拒绝。
   跨 VM 独占不做代码校验（配置静态受信），写入 spec「不做」。
3. GIC 陷入窗口默认 GICR 全在一个 2 MB 块里，旧 WARN 被删后没有守护。**已修**：编译期断言。
4. 参考文档过期（`stage2.md`、`current-architecture.md`）。**已更新**。
5. 测试提交单独编译不过（RED 靠编译错误）：沿用 HV-019 的先例；QEMU RED 已实际跑出（见上）。

修复后未再派评审：改动都是评审给出的具体修法，由 host 用例与完整 gate 覆盖。

## 已知缺口

- 跨 VM 窗口独占靠静态配置保证；动态授权（HV-045）时在入口校验。
- 未授权访问只 park 或转发，不向 guest 注入同步 abort。
- 直通设备的中断与 DMA 隔离（HV-027 / HV-028，无 SMMU）。

## 度量

派发 subagent 1 次（关卡② 评审）；评审打回 1 次；首次 gate 全绿。

## 下一步

阻塞解除：HV-027/ARM（H-233）。HV-Isolation-MultiArch 余下：HV-041（H-202）、XL-011 ADR（H-206）、
HV-042/通用（H-218，解锁 HV-019/ARM 阶段二）、HV-043（H-204）、HV-044（H-205）。
