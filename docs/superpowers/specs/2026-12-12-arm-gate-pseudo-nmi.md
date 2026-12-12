# Linux 门禁：VM0/VM1 开 pseudo-NMI，验证关中断忙等时 NMI 照样送达

日期：2026-12-12 · 架构：ARM64 · 范围：`Makefile`（`linux_smmu`）、`guest/pnmi_test/`、`tests/run_linux_xvm_test.py`、门禁 initramfs

## 背景与决定

[pseudo-NMI 报告](../../reports/2026-12-12-arm-pseudo-nmi.md)在 QEMU 上一次性证明了：Linux 开 `irqchip.gicv3_pseudo_nmi=1`
后，一个 CPU 用 PMR 关中断忙等时，另一个 CPU 发的 backtrace 请求（NMI 优先级的 SGI）照样送达；在 DS 修复之前（虚拟
`GICD_CTLR.DS` 读 0）两个 VM 都卡在启动。报告的「不做」写明：门禁内核没开 `ARM64_PSEUDO_NMI`，要长期守住端到端行为，
下次换门禁内核时一并打开。[大页一片](2026-12-12-mem-region-runs.md)的第 2 片已经把 `ARM64_PSEUDO_NMI` 与 `MAGIC_SYSRQ`
编进门禁内核，这一片把检查放进 `make test-linux`。

决定（2026-12-12）：本仓库自定范围，进展记在 epic HV-3 的评论里。时间盒半天。只加门禁检查，不改 hypervisor。

## 设计

- `linux_smmu` profile 加 `-DCONFIG_GUEST_PSEUDO_NMI=1`，`GUEST_BOOTARGS_BASE` 据此给两个 guest DTB 追加
  `irqchip.gicv3_pseudo_nmi=1`。放进 `CFLAGS` 而不是只改 bootargs：flags stamp 随之变化，已有构建目录里的旧 DTB 一定重建。
  其它 profile 的 bootargs 不变。`test-soak` 用同一构建，长跑也在 pseudo-NMI 下跑。
- 结果：VM0、VM1 用 PMR 关中断，VM2（DM 拉起，bootargs 由 DM 给）仍用 PSTATE.I，门禁两条路径都跑。
- `guest/pnmi_test/`：报告里的模块入库。挑另一个 CPU 在 IPI 处理函数里关中断 `mdelay(2000)`，目标进入忙等后（最多等 1 s）再过 200 ms，本 CPU
  `handle_sysrq('l')`；`init` 返回 `-EAGAIN`，不留在内核里。放进门禁 initramfs 根目录（VM0、VM1 共用）。
- test-linux 在 VM0、VM1 各自的首轮检查里（紧跟 `GICD_CTRL.DS=1` 断言）：dmesg 有 `Pseudo-NMIs enabled`；
  `insmod /pnmi_test.ko` 后，目标 CPU 的 `NMI backtrace for cpu N`（栈里有 `pnmi_spin`）出现在它的 `spin done` 之前。
  只截取模块第一行之后的 dmesg，不清空环形缓冲（后面的步骤还要读启动日志）。解析函数 `pnmi_backtrace` 进 `--self-test`。
- 设计模式：不新增结构。沿用门禁已有的「树外测试模块 + dmesg 判据」做法（`edu_dma`、`mmio_peek`）。

## 验证

- `--self-test`：送达在忙等内、送达在忙等后、栈里没有 `pnmi_spin`、没有模块输出四种情况。
- 门禁：`make test-linux` 打印 `vm0: NMI backtrace of cpu1 inside its masked spin`（vm1 同）。
- 反证：让 hypervisor 忽略 guest 对 SGI 优先级（`GICR_IPRIORITYR0..3`）的写入，NMI 的 SGI 留在复位的 0xA0，被关中断的
  PMR 挡住：VM0 的 `insmod` 卡在 RCU stall（`Sending NMI from CPU 0 to CPUs 1` 之后送不进去），门禁在这一步超时失败。
- 全套门禁（`make test` 不受影响，只有 `linux_smmu` 的 DTB 变了）。

## 不做

- VM2 不开 pseudo-NMI：它的 bootargs 由 DM 拼，留着 PSTATE.I 一路，两种关中断方式各有一个 VM 覆盖。
- 不测 pseudo-NMI 下的 perf NMI 和 hardlockup 检测器，只测 backtrace IPI 这一条。
- RK3588 未跑（板子暂停）。
