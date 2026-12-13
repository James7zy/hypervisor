# vGIC：CPU_OFF 时 LR 里的 LPI 留给本 vCPU，CPU_ON 后送达

日期：2026-12-12 · 架构：ARM64 · 范围：`vgic_lr_place.c`、`vgic.c`、`vgic_lr.h`、smmu 用例

## 背景与决定

[CPU_OFF 转交](2026-12-11-arm-vgic-cpu-off.md)把 LR 里仍 pending 的 SPI 按路由交给目标 vCPU，但 LR 里的 LPI 直接丢掉，
「不做」里写着要按 ITS collection 重新找目标。Linux 下线 CPU 前先 `MOVI` 迁走 LPI，但如果某个 LPI 已经列入这个 vCPU
的 LR（例如被 PMR 挡住、还没 ack），`lpi_move` 不动 LR 里的那份，随后的 CPU_OFF 就把它丢了：设备的 MSI 永远收不到。

硬件上不会丢：CPU interface 下电（`GICR_WAKER.ProcessorSleep`）时把已转发、未 ack 的中断退还给重分发器，LPI 回到
该重分发器的 pending 表，CPU 再上线时送达。

决定（2026-12-12）：LR 里 pending 的 LPI 在 CPU_OFF 时放回本 vCPU 的 LPI pending 集合（即它的 pending 表），CPU_ON 后
照常列入，不按 collection 重新找目标。对仍指向这个 vCPU 的 LPI，这与硬件一致。对 guest 在 CPU_OFF 前已 `MOVI` 走的
LPI，硬件很可能把未 ack 的那份收回、送到新目标（未对照 IHI0069 核实）；这里它要等原 vCPU 再上线。差别的根源是
`lpi_move` 不动已列入 LR 的副本；要改投就得从 INTID 反查 ITE，vITS 没有反查表。先不做，代码里记 `shortcut:`。
进展记在 epic HV-3。时间盒半天。

## 设计

- `vgic_lr_cpu_off`：INTID ≥ 8192 的槽，pending 就记入 `pend[]`，槽一律清零。LPI 没有 active 态，也不会是 HW 槽。
  `vgic_lr.h` 新增 `VGIC_LR_LPI_BASE`（host 测试不含 `arch/vm.h`），`vgic.c` 用 `_Static_assert` 保证它等于 `VGIC_LPI_BASE`。
- `vgic_cpu_off`：`pend[]` 里的 LPI 目标固定为自己，走原有「留在本 vCPU 集合、不本地 flush」那一支；SPI 照旧按路由转交。
- 留下的 LPI 在 vCPU 下线期间不会被别处取走（`vgic_vm_refill` / `vgic_vm_reprio` 跳过 OFF 的 vCPU，CPU_ON 只清 SGI），
  除非 guest 期间对它 `MOVI` / `DISCARD`：按 ITS 语义随之迁走或丢弃。
- 设计模式：不新增结构，复用 SPI 那一支。

## 验证

- host 测试（`vgic_lr_place_test.c`）：pending 的 LPI 进 `pend[]`；没有状态的 LPI 槽清零、不进 `pend[]`；SGI 仍丢弃。
- smmu 用例第 16–18 项：`MOVI` 到 vCPU1，vCPU1 设 PMR 0x90，edu 再发一次，50 ms 内不进来（列在 LR 里被挡）；vCPU1
  执行 PSCI `CPU_OFF`，主核用 `AFFINITY_INFO` 等它 OFF，再 `CPU_ON`；1 s 内由 vCPU1 收到且只收到一次。
  vCPU1 为此由 WFI 改为轮询主核写的步骤号。
- `make test-qemu-smmu` 三种变体通过（59 行 PASS）；hypervisor 两处改回 develop 的代码 → `WRONG at check I`（第 18 项）。

## 不做

- 下线时不按新 collection 改投：guest 若已 `MOVI` 走，这个 LPI 要等原 vCPU 再上线才送达，可能与硬件不同（见上）。
  触发条件：有 guest 让一个 CPU 长期下线，而直通 MSI 仍可能落在它 LR 里。届时为每个 LPI 记目标（MAPTI/MOVI/DISCARD
  时更新），`lpi_move` 也就能收回已列入的副本。
  已由 [下线时按 MOVI 后的目标改投 LPI](2026-12-12-arm-vits-lpi-offline.md) 补上（`lpi_move` 收回副本仍未做）。
- 第 16 项只能说明 LPI 被挡住，分不出它在 LR 里还是在 pending 集合里；走的是 LR 这条路径，由变异（改回 develop → 第 18 项失败）证明。
- LR 里的 SGI 照旧丢弃（发给 OFF vCPU 的 SGI 在 CPU_ON 时也丢，原设计）。
- RK3588 未跑。
