# ARM Linux 门禁：直通 MSI 下的 CPU 热插拔

## 背景与决定

Linux 门禁（`make test-linux`）已经覆盖了两项：
- VM2 在直通 INTx 下让 CPU1 下线、再上线；
- 直通 MSI 经 `smp_affinity` 在两个 vCPU 之间迁移。

但还没有检查过直通 MSI 在 CPU 热插拔下的行为。Linux 让 CPU 下线时，ITS 驱动在 `irq_migrate_all_off_this_cpu` 里发 MOVI，
然后才发 PSCI CPU_OFF。这条路径要同时经过 vITS 的 MOVI、物理 LPI 改投（`ptdev_msi_retarget`）和 `vgic_cpu_off`。
[CPU_OFF 时 LPI 改投](2026-12-12-arm-vits-lpi-offline.md) 刚改了 `vgic_cpu_off`，它只在 QEMU 的 SVM 用例里验证过，
没在真实 Linux 的热插拔里跑过。

决定（2026-12-12）：在 Linux 门禁的直通 MSI 段末尾，照 INTx 的写法加一个热插拔阶段。只改测试，不改 hypervisor。

时间盒：半天。属于 epic HV-3。

## 设计

MSI 亲和性检查结束时，edu 的 MSI 亲和性在 CPU1 上。新阶段做三件事：
1. CPU1 下线，edu 发一次 MSI，CPU1 再上线；
2. 把亲和性设回 CPU1，edu 再发一次；
3. 每一步都读 `/proc/interrupts`。

期望每阶段的计数增量是 CPU0 +1、CPU1 +1。另外检查 hypervisor 打出了 VM2 vCPU1 的 CPU_OFF 和 CPU_ON 两行。

设计模式：不引入新结构，照抄 INTx 热插拔阶段的写法。

## 验证

- `test-linux` 在 D 上 PASS，新阶段打印 `CPU0, CPU1 per phase [(1, 0), (0, 1)]`。
- 变异：让 vITS 的 MOVI 不改写 ITE。
  - 原样运行时，失败出现在前面已有的 MSI 亲和性检查（`(3, 3)`），它比新阶段先跑。
  - 临时去掉那段检查后再跑，新阶段失败，得到 `[(8, 0), (9, 0), (10, 0)]`：MSI 没能回到 CPU1。
  - 新阶段因此能独立发现 MOVI 失效。

## 不做

- 不刻意制造"MOVI 时 LPI 已列入 LR"的竞态。这个时间窗口在真实 Linux 里打不准，已由 smmu SVM 用例确定性地覆盖。
- RK3588 没有直通 PCIe 设备（HV-292），板上不跑这一项。
