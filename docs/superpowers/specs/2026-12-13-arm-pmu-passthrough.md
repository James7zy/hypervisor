# ARM：实时 VM 的 PMU 直通

日期：2026-12-13 · 架构：ARM64 · 范围：`guest/vm.c`、`vmexit.c`、`vm_config.h`、`common/vm/vm.c`、SVM 用例

- 来源：自定（扩大范围的决定，记在这里）。路线图在 QEMU 上能验证的 ARM 项已做完，剩下的都要等 RK3588；guest
  看不到 PMU（`perf` 不可用）是 guest 可见的最大缺口。ACRN 对应的是给 RTVM 的 PMU 直通
  （`GUEST_FLAG_PMU_PASSTHROUGH`）。Jira 无对应 issue（不新建），进展记到 HV-204（陷入与 ID 过滤，PMU 隐藏的出处）。
- 风险：R2（EL2 陷入配置；PMU 状态在 VM 之间的隔离）
- 时间盒：2026-12-13 至 2026-12-15，三片：
  1. hypervisor 侧直通（本片）：静态配置的实时 VM，SVM 用例验证计数；
  2. DM 启动的实时 VM：`--pmu`、设备树 PMU 节点、Linux 门禁里 `perf` 计数；
  3. 溢出中断：物理 PPI 23 像 vtimer 一样以 HW 链接列入，guest 采样。
  到期未完成的部分记为已知缺口。
- 状态：第 1 片完成（2026-12-13）。

## 背景与决定

现在所有 guest 的 PMU 访问由 `MDCR_EL2.TPM/TPMCR` 陷入并 UNDEF，ID 过滤把 `ID_AA64DFR0_EL1.PMUVer` 报成 0
（[陷入减法](2026-12-03-hv009-trap-reduction-design.md)）。理由是 EL2 不保存、不切换 PMU 状态：共享 pCPU 的
两个 VM 会互相看到计数。

实时 VM 的每个 vCPU 独占一个 pCPU，所以它运行期间那个 pCPU 上没有别的 guest，不需要切换 PMU 状态。
post-launched 的实时 VM 由 `affinity_check` 保证（别的 VM 不能放上去，它也不能放到别人的 pCPU 上，静态 VM 也算在
内）；静态配置的实时 VM 以前没有，这一片是第一个，所以 `vm_init` 新增检查：静态实时 VM 的 pCPU 不能和任何静态
VM（含它自己的另一个 vCPU）共用，否则启动即停机（`vm_rt_pcpu_shared`）。决定：只给实时 VM 直通，不做通用的
vPMU。

- `vm_config_arch.pmu`：VM 要 PMU。`vm_arch_create` 拒绝非实时 VM 带这个标志，CPU 没有 PMUv3（PMUVer 为 0 或
  0xF）或没有事件计数器（`PMCR_EL0.N` 为 0：HPMN 为 0 要 FEAT_HPMN0）时同样拒绝。post-launched VM 的 `rt` 在
  创建之后才由 DM 设置，所以用的地方再判一次：`vm_arch_pmu` = `arch.pmu && rt`，`MDCR_EL2` 与 ID 过滤都看它。
  第 2 片的 `--pmu` 以此为前提；另外 `vm_arch_create` 看到的 `rt` 是板级配置拷进 `launch_cfg` 的值，所以第 2 片要么
  要求板级配置 `rt=true`，要么把 `rt` 检查挪到 `vm_start`。
- `MDCR_EL2` 改为按 vCPU：`vcpu_arch_load` 与 `vcpu_arch_resume` 写入这个 vCPU 的值，调试寄存器的陷入照旧。
  直通的 vCPU 清掉 `TPM/TPMCR`，HPMN 取 `PMCR_EL0.N`（全部计数器），有 PMUv3p1 时置 `HPMD`（EL2 不计事件）；
  其余 vCPU 保持 `TPM/TPMCR`，HPMN 沿用 pCPU 上的当前值（启动时固件留下的，或直通 VM 跑过后的
  N；PMU 全被陷入，没有影响）——没有 PMUv3 的 CPU 上 EL2 读 `PMCR_EL0` 是 UNDEFINED，所以只为直通 VM 读它。
- 冷启动加载（`vcpu_arch_load`）时，直通 vCPU 把它 pCPU 上的 PMU 清成复位状态：计数器清零并停止、中断与溢出
  标志清掉、事件类型与过滤清零、EL0 访问关闭。上一个实时 VM 的计数不会留给下一个；别的 VM 都被陷入，看不到
  残留。
- ID 过滤：直通 VM 读 `ID_AA64DFR0_EL1` 时保留物理 PMUVer，其余照旧隐藏。

`shortcut:` guest 仍能看到它自己 pCPU 上 EL2 的部分时间（它自己的退出、发给它的 kick）：没有 PMUv3p1 的 CPU
（QEMU `cortex-a72`）没有 `HPMD`，事件类型的 NSH 位置 1 就能数到 EL2；有 `HPMD` 时周期计数器在 EL2 照样计数，
除非 guest 自己置 `PMCR.DP`——在 EL2 停周期计数要 `MDCR_EL2.HCCD`（PMUv3p5），RK3588 的 A76/A55 没有。只是
实时 VM 自己 pCPU 上的 EL2 时间，接受；哪天有 VM 不能被允许计时 EL2，就改成完整切换 PMU。

设计模式：沿用 `vm_config_arch` 的按 VM 标志（`tee_client` 的先例）与 vCPU 切入时写 EL2 寄存器的现有落点
（`VMPIDR_EL2`），不引入新结构。不采用 KVM 式的仿真 vPMU（每次访问陷入、用宿主计数器模拟）：要一套事件调度，
而直通对独占 pCPU 已足够。

## 验证（第 1 片）

- 新 profile `svm_pmu`：`svm_dual` 加上 VM1 为实时 VM、带 `pmu`，独占 pCPU 2、3。
- SVM 用例 `pmu`（VM1；VM0 跑 `basic`），`make test` 新增 `test-qemu-pmu`，跑在 `cortex-a76`（PMUv3p1，
  所以 `HPMD` 分支也走到）：
  - PMUVer 不为 0；`PMCR_EL0` 读不陷入，N 不为 0；加载时计数器全停、周期计数为 0。
  - 周期计数器计数；事件计数器 0 数到 5 次 SW_INCR（QEMU TCG 只在 `-icount` 下数指令，所以不用 INST_RETIRED）。
  - vCPU1 把 PMU 弄脏（计数器开着、数过 SW_INCR、非零的事件类型与周期过滤、打开 EL0 访问与溢出中断，并确认
    确实脏了）后 CPU_OFF，再 CPU_ON 到同一 pCPU：PMU 是复位状态。
- 别的 VM 仍看不到 PMU：默认 profile 的 `traps`、`undef` 用例走同一段代码（`arch.pmu` 为假），照旧通过。
- QEMU 变异 6 个全部被杀：去掉 `pmu_reset`、直通 VM 仍陷入 PMU、直通 VM 的 PMUVer 仍隐藏、VM1 去掉 `rt`
  （`vm_arch_create` 拒绝，VM1 起不来）、复位不清事件类型、复位不清周期过滤。
- host：`sched_test` 的 `rt_static_case` 覆盖 `vm_rt_pcpu_shared`（与别的静态 VM 共用、自己两个 vCPU 共用、
  未用的槽不算、post-launched 不归它管）；2 个变异被杀。
- `struct vcpu` 的通用尾部字段偏移随 `mdcr_el2` 后移，`check_offsets_target.c` 的钉住值随之更新。
- 门禁 `gates.sh` 六项。

## 不做

- 非实时 VM 的 PMU（要切换全部 PMU 状态或仿真）。
- 溢出中断与采样（第 3 片）。
- PMU 的 SPE、BRBE、trace：照旧隐藏。
