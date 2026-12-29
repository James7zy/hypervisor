# ARM：实时 VM 的 PMU 直通

日期：2026-12-13 · 架构：ARM64 · 范围：`guest/vm.c`、`vmexit.c`、`vm_config.h`、`common/vm/vm.c`、`vm_lifecycle.c`、`hypercall.c`、DM、SVM 用例、Linux 门禁

- 来源：自定（扩大范围的决定，记在这里）。路线图在 QEMU 上能验证的 ARM 项已做完，剩下的都要等 RK3588；guest
  看不到 PMU（`perf` 不可用）是 guest 可见的最大缺口。ACRN 对应的是给 RTVM 的 PMU 直通
  （`GUEST_FLAG_PMU_PASSTHROUGH`）。Jira 无对应 issue（不新建），进展记到 HV-204（陷入与 ID 过滤，PMU 隐藏的出处）。
- 风险：R2（EL2 陷入配置；PMU 状态在 VM 之间的隔离）
- 时间盒：2026-12-13 至 2026-12-15，三片：
  1. hypervisor 侧直通：静态配置的实时 VM，SVM 用例验证计数（完成）；
  2. DM 启动的实时 VM：`--pmu`、设备树 PMU 节点、Linux 门禁里 `perf` 计数（完成）；
  3. 溢出中断：物理 PPI 23 以 HW 链接列入（走直通 SPI 的路，不走 vtimer 的 LR0），guest 采样（完成）。
  到期未完成的部分记为已知缺口。
- 状态：三片都完成（2026-12-13）。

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
  要求板级配置 `rt=true`，要么把 `rt` 检查挪到 `vm_start`。（第 2 片的做法：PMU 随 `rt` 一起由 `vm_set_affinity` 设置并
  检查，见下文。）
- `MDCR_EL2` 改为按 vCPU：`vcpu_arch_load` 与 `vcpu_arch_resume` 写入这个 vCPU 的值，调试寄存器的陷入照旧。
  直通的 vCPU 清掉 `TPM/TPMCR`，HPMN 取 `PMCR_EL0.N`（全部计数器），有 PMUv3p1 时置 `HPMD`（EL2 不计事件）；
  其余 vCPU 保持 `TPM/TPMCR`，HPMN 沿用 pCPU 上的当前值（启动时固件留下的，或直通 VM 跑过后的
  N；PMU 全被陷入，没有影响）——没有 PMUv3 的 CPU 上 EL2 读 `PMCR_EL0` 是 UNDEFINED，所以只为直通 VM 读它。
- 冷启动加载（`vcpu_arch_load`）时，直通 vCPU 把它 pCPU 上的 PMU 清成复位状态：计数器清零并停止、中断与溢出
  标志清掉、事件类型与过滤清零、EL0 访问关闭。上一个实时 VM 的计数不会留给下一个；别的 VM 都被陷入，看不到
  残留。
- ID 过滤：直通 VM 读 `ID_AA64DFR0_EL1` 时保留物理 PMUVer，其余照旧隐藏。
  > 2026-12-28 补：最高报 PMUv3p8，0xF 读 0；`ID_DFR0_EL1.PerfMon` 同样处理，见 [ID 白名单](2026-12-28-id-hidden-features.md)。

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

## 第 2 片：DM 启动的实时 VM

- 标志从 `vm_config_arch.pmu` 挪到通用的 `vm_config.pmu`：post-launched VM 的值由通用的 `vm_set_affinity`
  和 `rt` 一起设置，通用代码不能碰 arch 的字段。硬件条件变成 arch 钩子 `vm_arch_pmu_ok`（ARM：有 PMUv3 且
  `PMCR_EL0.N` 不为 0；x86 暂时一律为假，`--pmu` 被拒）。静态 VM 照旧在 `vm_arch_create` 检查。
  `shortcut:` 硬件条件在调用方的 pCPU（post-launched VM 是 Service VM 的）上判，假定各 pCPU 的 PMU 相同；QEMU 与
  RK3588（A55、A76 都是 PMUv3、6 个计数器）成立，哪块板的核不一样再改成启动时按 pCPU 记录。
- 超级调用 ABI 1.12：`HC_VM_SET_AFFINITY` 的 flags 加 `HC_AFFINITY_PMU`，只能和 `HC_AFFINITY_RT` 一起给，CPU
  没有 PMU 时同样 `EINVAL`。下一次 create 恢复板级配置（不带 PMU）。HSM 原样转发 flags，内核模块不改代码，
  uapi 只加 `HV_HSM_AFFINITY_PMU`。
- DM：`--pmu` 只能跟 `--rtvm` 一起用（否则打印用法）；`vm_set_affinity` 改为直接收 `HV_HSM_AFFINITY_*`。
  设备树加 `pmu { compatible = "arm,armv8-pmuv3"; }`：通用 PMUv3 驱动适用于所有核；不给 `interrupts`，Linux
  只计数不采样（第 3 片）。
- 门禁内核打开 `PERF_EVENTS`、`HW_PERF_EVENTS`、`ARM_PMU`、`ARM_PMUV3`（`guest/linux-6.12-qemu_virt.config`），
  镜像钉住值随之更新；全部模块按新内核重编。新的静态小程序 `guest/pmu_count`：用 `perf_event_open` 数自己的
  用户态周期。

设计模式：沿用 `rt` 的通路（DM 选项 → HSM ioctl flags → 超级调用 flags → `launch_cfg`），只多一位；硬件条件
用和其它 `vm_arch_*` 一样的 arch 钩子，不加新结构。

## 验证（第 2 片）

- Linux 门禁的实时 VM2 一步改为 `--rtvm --pmu`：
  - VM2 的设备树多一个 `pmu` 节点，其余不变；
  - VM2 里 `pmu_count` 数到非零周期；
  - Service VM 里 `pmu_count` 得到 `ENOENT`（PMU 对它隐藏，PMU 驱动探测失败）；
  - 不带 `--rtvm` 的 `--pmu` 打印用法、返回 2。
- host：`vm_lifecycle_test`（不带 rt、CPU 没有 PMU 时拒绝，带上后 `pmu` 置位，create 后清掉）、
  `hypercall_test`（ABI 1.12、PMU 不带 RT 拒绝、RT|PMU 生效、未知位仍拒绝）、`vmmapi_test`（flags 原样
  转发）、`guest_fdt_test`（`--pmu` 多出 PMU 节点，别的树里没有）。
- 门禁 `gates.sh` 六项；Linux 门禁用新镜像。

## 第 3 片：溢出中断

- 物理 PPI 23（`BOARD_PMU_IRQ`，QEMU virt 与 RK3588 都是 PPI 7）启动时配成 Group 1、优先级 0xA0，但不使能；直通
  vCPU 冷启动加载时，`pmu_reset` 之后 `vgic_pmu_reset` 清掉上一个留下的 pending/active（物理的和这个 vCPU 的
  pending 位），再使能。
- 中断处理：当前 vCPU 的 VM 有 PMU，就只做 priority drop，把它挂到这个 vCPU 的 PPI 23 上（`vgic_pmu_pend`，复用
  SPI 的 pending 集合——第 0 个字本来就覆盖 0..63），`vgic_flush` 把它列成 HW=1、pINTID 23 的 LR：物理中断一直
  Active，直到 guest 的 EOI 经 HW 链接把它 deactivate，电平线不会风暴（与直通 SPI 同一规则）。别的情况是 VM 走了
  以后留下的计数器：屏蔽并 deactivate，下一个 PMU vCPU 加载时再使能。
  2026-12-28 补：确认暂停之后没有当前 vCPU，被暂停的 PMU VM 自己的溢出也走这一支，所以 `vcpu_arch_resume` 也使能它（[spec](2026-12-28-lifecycle-model.md)）。
  再补：BLOCKED 的 vCPU 没人换入就等不到那次使能，所以这一支还对绑定在本 pCPU 的 PMU vCPU 调 `sched_wake`（[lost-wakes](2026-12-28-lost-wakes.md) F3）。
  2026-12-26 补：flush 一轮放不下时，挤出的 PPI 23 原来会误进 SGI 队列（按整个 want 字移位，C 的未定义行为，实际是第 23 位），之后可能再列入一次、不带 HW 链接；现在它只留在 pending 集合里。见 [vGIC 随机测试](2026-12-26-vgic-fuzz.md)的 F2。
- DM 的 PMU 节点加 `interrupts = <GIC_PPI 7 level>`，Linux 能采样。

设计模式：沿用直通 SPI 的 HW 链接与 pending 集合，`take()` 只为 PPI 补一个物理 INTID 的查询（`pend_ppi_phys`），
不另造一套 vtimer 式的 LR0 专用路径。

- guest 写 GICR_ICPENDR0/ICACTIVER0 清掉已列入的 PPI 23 时，物理 PPI 在这个 vCPU 的重分发器上 deactivate（不是
  GICD 的 ICACTIVER，那对 PPI 是 RAZ/WI）；PPI 23 在 pending 集合里等着时，GICR_ISPENDR0 读得到它，guest 之后
  再使能它也会立刻投递。

~~`shortcut:` guest 在 PPI 23 的 HW=1 副本 Active 时自己写 GICR_ISPENDR0，会把 Pending 并进那个 LR，HW=1 不允许这种
状态；Linux 从不手动 pend PPI 23。真有 guest 这么做时，把这次写转到物理 PPI 的 pending 上。~~

> 2026-12-24 补：这条低估了问题。普通的 perf 采样在第一次溢出时就写出 HW Pending+Active，还会多注入 PMU 中断（flush 从不清 PPI 23 的 pending 位）。已修复：Active 的 HW 槽不再合并 pend，挡回来的 pend 交给物理 PPI。见[报告](../../reports/2026-12-24-arm-vgic-hw-lr-state.md)。交给物理 PPI 的 pend 在 GICR_ISPENDR0 里读不到，是已知缺口。

## 验证（第 3 片）

- SVM `pmu` 用例：
  - VM1 的两个 vCPU 各自连着两次溢出、两次中断，不多不少；第二次能来，是因为 guest 的 EOI 经 HW 链接
    deactivate 了第一次的物理 PPI。
  - 每一轮的第一次溢出发生在虚拟 PPI 23 还关着的时候：GICR_ISPENDR0 读到它 pending，guest 一使能就到。
  - vCPU1 第一轮故意在虚拟 PPI 23 关着的时候溢出（物理 PPI 停在 Active），CPU_OFF 再 CPU_ON 后照样能收到中断。
- QEMU 变异 5 个，杀掉 4 个：列成软件 LR、加载时不使能、加载时不清物理 Active、处理时一律当残留。
  - 存活的是“加载时不清这个 vCPU 的 pending 位”：残留的 pending 位与下一次真实溢出是同一位，合成一次中断，
    guest 看不出差别。代码保留它，作为加载时的清理。
  - 复审后加的 2 个都杀掉：使能时不排空 pending 集合、GICR_ISPENDR0 读不到等着的 PPI 23。
  - 没有覆盖：guest 写 ICACTIVER0 清掉已列入的 PPI 23 时在重分发器上 deactivate（Linux 只在 CPU 上线、LR 还空着时写它）。
- host：`guest_fdt_test` 检查 PMU 节点带 PPI 7。
- Linux 门禁：实时 VM2 里 `pmu_count sample` 每 100000 周期采样一次，`/proc/interrupts` 的 arm-pmu 计数大于 0。
  initramfs 换了 `pmu_count` 与 `/hyper-dm`，钉住值更新；Image 不变。

## 不做

- 非实时 VM 的 PMU（要切换全部 PMU 状态或仿真）。
- x86 的 PMU 直通（`vm_arch_pmu_ok` 为假）。
- `HC_VM_QUERY` 报告 PMU 位：DM 自己知道它要了什么，没有别的调用方。
- PMU 的 SPE、BRBE、trace：照旧隐藏。
