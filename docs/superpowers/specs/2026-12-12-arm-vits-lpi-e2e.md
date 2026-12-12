# vITS 端到端用例：edu 的 MSI 成为 LPI，INV 之后改了的优先级生效

日期：2026-12-12 · 架构：ARM64 · 范围：`tests/svm/cases/smmu.c`、`tests/svm/expect/smmu*.txt`

## 背景与决定

[INV 一片](2026-12-12-arm-vits-inv-reprio.md)让 `INV`/`INVALL` 刷新每个 vCPU，使已在 LR 里的 LPI 带上新优先级，
但「不做」里写着：没有 LPI 的 QEMU 端到端用例，现有 SVM 用例都不驱动 vITS，要从裸机搭 Device/Collection 表、ITT、配置表和
pending 表。Linux 门禁里 VM2 的 edu 用 ITS MSI，只覆盖送达，不覆盖改优先级。

决定（2026-12-12）：在 `svm_smmu` 的 VM1（静态 VM，直通 edu，有 vITS）里补这一步，不新建 profile；中断由 edu 自己的
MSI 产生，走真实路径（edu → SMMU → 物理 ITS → EL2 → `vits_inject_msi`），不走 `HC_VM_INJECT_MSI`。进展记在 epic HV-3。
时间盒半天。

## 设计

- `smmu.c` 第 4 步 `vits_lpi()`，在 VM1 的 2 MB 里 DMA 缓冲之后放：LPI 配置表（`PROPBASER`，14 位 ID，两页）、pending 表
  （64 KB 对齐）、Device 表与 Collection 表（`BASER0/1`，各一页）、ITT、命令队列（`CBASER`，一页）。
- 命令：`MAPD`（DeviceID 0x10，即 VM1 眼里 00:02.0 的 edu，1 位 EventID）、`MAPC`（ICID 0 → vCPU0）、`MAPTI`（event 0 →
  LPI 8192）、`SYNC`；`CREADR` 追上 `CWRITER` 即全部执行。edu 的 MSI 能力指向 `GITS_TRANSLATER`，data 为 event 0。
- 检查：edu 发一次中断，LPI 8192 送达；PMR 0x90 下以 0xA0 再发一次，100 ms 内不进来；配置表改成 0x80 而不发 `INV`，
  100 ms 内仍不进来（ITS 缓存配置，架构允许）；发 `INV` 后 200 ms 内在屏蔽未开时进来，恰好一次。
- VM0（`smmu_unassigned`）打印前的等待从 1 s 加到 2 s，让 VM1 多出的这一步先打完（共用一个控制台）。
- `svm-smmu.elf`、`svm-smmu_unassigned.elf` 加 `-mgeneral-regs-only`（同 `ctxsw`、`ioreq` 等用例）：失败分支里
  `char msg[] = "..."` 被 GCC 用 q 寄存器拷贝，guest 没开 FP/SIMD，一失败就陷入卡死，报不出是哪一项。
- 设计模式：不新增结构，沿用 SVM 用例「裸机驱动 + 期望行」的做法。

## 验证

- `make test-qemu-smmu`：普通、stage-1 被拒、桥后三种，前后两种都打印两行新期望。
- 变异：`vits_mmio` 在 `INV` 后改回 `vgic_vm_refill`（修复前的代码），两行期望都 FAIL，VM1 打印
  `vITS LPI WRONG at check 6`（`INV` 后仍被挡住）。

## 不做（已知缺口）

- 加 `-mgeneral-regs-only` 之前，变异下 VM1 在第 6 项之后没有任何输出，一度像是 EL2 停住；逐步打心跳后查明是上面那条
  SIMD 拷贝在失败分支里陷入，与 hypervisor 无关。
- `EnableLPIs` 路径（`vits_lpis_enabled` → `vgic_vm_refill`）会重载整个 VM 的配置缓存，却不刷新别的 vCPU 的 LR 副本：
  vCPU0 已列入 LPI（0xA0，被 PMR 挡住），guest 不发 `INV` 就把配置改成 0x80，再由 vCPU1 打开 `EnableLPIs`，就得到
  「缓存 0x80、LR 0xA0」。架构允许不经 `INV` 一直用缓存值，vCPU0 下次 flush 即纠正，只影响该 guest；Linux 每个 CPU 启动时
  打开 `EnableLPIs` 且总发 `INV`，实际碰不到。评为低，不改；需要时改用 `vgic_vm_reprio`（每次 `EnableLPIs` 多一次 kick）。
- 用例只在 QEMU 上有效：VM1 MMU 关闭，表都是 Device 写入，EL2 经可缓存映射读；真机上 `INV` 的 `cfg_load` 可能读到
  `EnableLPIs` 时缓存下的旧行。移植到 RK3588 前要先处理缓存维护（edu 本来也只在 QEMU 上有）。
- `MOVI`、`DISCARD`、`INVALL` 的端到端用例不在本片。`INVALL`、`DISCARD` 已由 [INVALL/DISCARD 端到端](2026-12-12-arm-vits-invall-discard-e2e.md) 补上；`MOVI` 已由 [MOVI 端到端](2026-12-12-arm-vits-movi-e2e.md) 补上。
- RK3588 未跑（板子暂停）。
