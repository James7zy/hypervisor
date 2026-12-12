# vITS 端到端：MOVI 把 edu 的 LPI 迁到 vCPU1 再迁回

日期：2026-12-12 · 架构：ARM64 · 范围：`tests/svm/cases/smmu.c`、`tests/svm/expect/smmu*.txt`

## 背景与决定

[INVALL/DISCARD 端到端](2026-12-12-arm-vits-invall-discard-e2e.md) 留下 `MOVI`：VM1 配了两个 vCPU（`vcpu_pcpu = {2, 3}`），
但 smmu 用例只启动 vCPU0。`MOVI` 在 vITS 里改 ITE 的 collection、搬 pending 位（`lpi_move`），并经
`ptdev_msi_retarget` → `vm_arch_msi_bind` → `gic_its_map` 把物理 LPI 改投到新 vCPU 所在的 pCPU；host 测试只覆盖前半。

决定（2026-12-12）：在同一个 VM1 第 4 步后面启动 vCPU1 并做 `MOVI`。进展记在 epic HV-3。时间盒半天。

## 设计

接在第 12 项之后：

- 第 13 项：PSCI `CPU_ON` 启动 vCPU1，入口 `smmu_sec_entry`（自己的栈）。vCPU1 清零自己的 pending 表，执行
  `svm_gic_el1_init`，写 RD1 的 `PENDBASER`，打开 `EnableLPIs`（配置表是整个 VM 共用的一份），再打开 IRQ，置标志。
  主核最多等 1 s。
- 第 14 项：`MAPC`（collection 1 → RD1）、`MOVI`（event 0 → collection 1）、`SYNC` RD1；edu 再发一次，必须由 vCPU1
  收到。中断处理函数用 `MPIDR_EL1.Aff0` 区分两个 vCPU。
- 第 15 项：`MOVI` 回 collection 0；edu 再发一次，必须回到 vCPU0，且只到一次。
- vCPU1 原先进入 WFI（单独在 pCPU3，TWI 未置位，WFI 直通）；[CPU_OFF 保留 LPI](2026-12-12-arm-vgic-cpu-off-lpi.md)
  一片起改为轮询主核写的步骤号。
- 设计模式：不新增结构，副核入口沿用 `pause_smp` 用例的写法。

## 验证

- `make test-qemu-smmu`：普通、stage-1 被拒、桥后三种都通过（57 行 PASS），多出一行期望。
- 变异：`CMD_MOVI` 不写回 ITE，打印 `WRONG at check E`（第 14 项，中断仍落在 vCPU0）。

## 不做

- 物理一侧的改投（`gic_its_map` 发出的物理 `MOVI`）在 guest 看来不可区分：即使不改投，LPI 落在 pCPU2，
  `vits_inject_msi` 也会跨 pCPU 注入并 kick vCPU1。这一条只影响延迟，不影响送达，用例不覆盖。
- `MOVI` 搬运一个已被 PMR 挡住的 pending LPI：已列入 LR 的那份按设计留在原 vCPU（`lpi_move` 的注释），用例不去固定这一点。
- `svm_gic_el1_init` 把 `GICR_WAKER` 写在 SGI 帧（+0x10000+0x14）而不是 RD 帧，写入被忽略；vGIC 不看 WAKER，
  目前无害。是原有问题，不在本片修。
- RK3588 未跑（串口问题见 HV-3 评论）。
