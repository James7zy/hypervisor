# arch 钩子契约表

> 2026-12-01 建立（HV-044，[H-205](https://linear.app/jamestam/issue/H-205)）。取代
> [M11 arch-boundary 对齐 spec](../superpowers/specs/2026-10-04-m11-arch-boundary-alignment.md)
> 里只登记 5 个钩子、x86 列写 VMX、另有 RISC-V 列的“钩子可移植性表”。
> 依据：[ADR-0015](../adr/0015-arch-boundary-core-vs-arch.md)（边界）、
> [ADR-0032](../adr/0032-multi-arch-targets-and-selection.md)（ARM64 > AMD > Intel，编译期选择，RISC-V 不做）、
> [ADR-0033](../adr/0033-generic-virq-core.md)（virq 核心）。

通用代码只能经这 49 个钩子进入架构层（PMU 直通加了 `vm_arch_pmu_ok`；HV-034 加了 `vm_arch_reset`；HV-032 补登了 HV-038 漏登的 `cpu_arch_map_ram/unmap_ram`；HSM-009 加了 `vm_arch_dev_*` 三个；MSI 直通/通用加了 `vm_arch_msi_bind/unbind` 与 `iommu_arch_msi_window`，并按下面三个头文件里的声明重数了一遍：原来写的 38 漏了之后加的几个）；钩子全集以 x86 的链接为准：
`hypervisor/arch/x86/common/*.c` 与 `svm/`（`X86=svm`）实现了全部钩子；HV-019/AMD 搬走最后三个之后，`stub/hooks.c` 已删除（没有弱符号默认实现，缺一个就链接失败，
`make test-x86-stub` 把关）。声明在
`include/cpu.h`（物理 CPU）、`include/vm.h`（VM/vCPU）与 `include/iommu.h`（DMA 隔离，HV-028/通用 起）。

**新增钩子的评审问题**：AMD 和 Intel 各自怎么实现？写不出 AMD 一列的钩子不能合入。

**AMD 列的证据（2026-12-02，HV-048 spike）**：在 QEMU TCG（`-cpu qemu64,+svm,+npt`）上实测了 `cpu_arch_init`、`vm_arch_create`、`vcpu_arch_reset`、
`vcpu_arch_run`（不含 `VMLOAD`/`VMSAVE`）的核心路径，以及 `vcpu_arch_load`（全部刷新的回退）、`vcpu_arch_io_complete`（RIP 前进；HV-053 起 MMIO 的同步路径也走它的完成函数）、
`vm_arch_mem_region`（映射与 NPF）、`vm_arch_gpa2hpa`（软件遍历 NPT）的一部分；ADR-0033 flush 的 `EVENTINJ` 路径也跑过。HV-042/AMD 片 B1 起
`irq` 场景跑过 vLAPIC 的 xAPIC 页、EVENTINJ 注入与 `V_IRQ` + VINTR 窗口（ADR-0033 B1 修订），片 C 起还有 LAPIC 定时器的三种模式与 HLT 唤醒（guest 的 TSC-deadline 是模拟的），片 B2 起还有 x2APIC 的 MSR 接口与发给自己的 ICR / SELF_IPI（vCPU 间 IPI 与它的唤醒顺序不可达：x86 还没有 AP 启动，HV-054），片 D 起还有 vIOAPIC 的边沿 / 电平线（DM 线经 `HC_VM_IRQLINE`）、EOI 广播与解除屏蔽时的重采样。其余是纸面。TCG 没有 NRIPS、VMCB clean、FlushByAsid、DecodeAssists、
物理 TSC-deadline，这些路径要真机验证。详见 [HV-048 报告](../reports/2026-12-02-hv048-svm-spike.md)。

## 列说明

- **调用方 / 上下文**：谁调、在哪个 pCPU、中断是否屏蔽。
- **锁 / 前置**：调用时持有的锁与必须成立的状态。
- **ARM**：现有实现（`arch/arm64/`）。
- **AMD（SVM/NPT）**：设计草案；标“已实现 / 部分实现”的行已落地（XL-018/019、HV-052），其余仍是草案。
- **Intel（VMX/EPT）**：是否阻断移植；Intel 主要移植 ACRN，括号内为对应的 ACRN 机制。

## 物理 CPU 钩子（`include/cpu.h`）

| 钩子 | 语义 | 调用方 / 上下文 | 锁 / 前置 | ARM | AMD（SVM/NPT） | Intel（VMX/EPT） |
|---|---|---|---|---|---|---|
| `cpu_arch_init()` | 启动 pCPU 上一次性的架构初始化 | `boot/main.c`，启动 pCPU，控制台已可用 | 无锁；单核阶段 | 确认在 EL2、GICv3、EL2 timer、`CNTHCTL_EL2` | CPUID `8000_000A` 查 SVM/NPT，置 `EFER.SVME`，写 `VM_HSAVE_PA`，LAPIC 初始化；HV-046/AMD 起每个 pCPU 还查 NX、置 `EFER.NXE`、把 host PAT 第 1 项改成 WC（`x86_virt_cpu_init`） | 不阻断（ACRN `init_vmx`：`CR4.VMXE`、VMXON 区、feature-control MSR） |
| `cpu_arch_halt()` | 永久停下本 pCPU（noreturn） | `boot/main.c`、`vm.c` 的致命配置错误 | 任意 | 屏蔽中断后 `wfi` 死循环 | `cli; hlt` 循环 —— **已实现**：`arch/x86/common/cpu.c`（XL-018） | 不阻断（同 AMD） |
| `cpu_arch_system_off()` | 让平台断电（noreturn）；平台不支持时停下本 pCPU | `vm_lifecycle.c` 的 `vm_guest_stop`：最后一个 VM 关机时（HV-033） | 任意 | SMC 发 PSCI SYSTEM_OFF，固件返回则 `cpu_arch_halt` | 启动时从 FADT 取 PM1a/PM1b、从 DSDT 取 `\_S5`，写 SLP_TYP \| SLP_EN；S5 不可用或 100 ms 后仍在跑则 `cpu_arch_halt`（HV-062） | 同 AMD（共用 `arch/x86/common`） |
| `cpu_arch_power_on(pcpu)` | 让 `pcpu` 从 hypervisor 次核入口开始跑 `secondary_main` | `vm.c`，启动 pCPU | 无锁；目标 pCPU 尚未上电 | 物理 PSCI `CPU_ON`（SMC 进固件） | LAPIC ICR 发 INIT-SIPI-SIPI，实模式 trampoline 进长模式（x86 公共层）—— **已实现**：`arch/x86/common/smp.c` + `head.S`（XL-019；ACPI MADT 编号，BSP 为 pCPU0，上线后两次 kick 握手） | 不阻断（同 AMD，ACRN `start_pcpus`） |
| `cpu_arch_idle()` | 调度器最后一次检查后的一次空闲等待 | `sched.c` 调度循环 | 中断屏蔽；`idle_window = 1`；不持锁 | `dsb; wfi`：屏蔽状态下合法路由的 IRQ 仍能唤醒 | 屏蔽状态下 `hlt` 不会被唤醒：实现为 `sti; hlt`（STI 影子保证无竞态窗口），中断在钩子内被接收 —— **已实现**：`sti; hlt; cli`，`arch/x86/common/lapic.c`（XL-019） | 不阻断（同 AMD）。契约差异：x86 的中断在 idle 内就被处理，随后的 `irq_enable` 只是空操作 |
| `cpu_arch_irq_enable()` / `cpu_arch_irq_disable()` | 打开并同步待处理中断的识别，再关上 | `sched.c`，紧跟 idle | 不持锁；`idle_window` 保持到重新屏蔽 | `daifclr/daifset #2` + `isb` | `sti` / `cli`（`sti` 后有一条指令的影子）—— **已实现**：`sti; nop` / `cli`，`lapic.c`（XL-019） | 不阻断 |
| `cpu_arch_kick(pcpu)` | 异步通知 `pcpu` 重新检查可运行工作 | `sched.c`（唤醒、暂停、远端投递）；x86 `common/vintr.c` 的 vCPU 间 IPI（目标 RUNNING 时，HV-042/AMD B2），任意 pCPU | 可持锁调用；请求写入须在通知前可见 | `dsb ish` 后发 `BOARD_KICK_SGI`（两块板都是 SGI 7） | LAPIC 固定向量 IPI；x2APIC 的 ICR 写不是序列化指令，之前要 `mfence` —— **已实现**：xAPIC MMIO，向量 0xF0，ICR 两次写在关中断下完成，`lapic.c`（XL-019；x2APIC 未做） | 不阻断（同 AMD；ACRN `send_single_ipi`） |
| `cpu_arch_now()` | `hv_timer` 的单调计数（ADR-0041 规则 1） | `common/timer/hv_timer.c` 的 `hv_timer_expire`；`sched.c` 武装时间片；x86 `common/vintr.c` 的 vLAPIC 定时器 | 本 pCPU | `CNTPCT_EL0` —— **已实现**（HV-050，`vtimer.c`） | `rdtsc`（不变 TSC；不是不变 TSC 时启动打印警告）—— **已实现**（HV-042/AMD 片 A，`lapic.c`） | 不阻断（`rdtsc`，ACRN `hv_timer`） |
| `cpu_arch_timer_freq()` | 计数频率（Hz） | `sched.c` 武装时间片（0 = 不武装）；x86 `common/vintr.c` 的 `x86_vcpu_reset`（由 `vcpu_arch_reset` 调用）算 vLAPIC 周期下限 | 本 pCPU | `CNTFRQ_EL0` —— **已实现**（HV-050） | TSC 频率：与 LAPIC 在同一个 10 ms PIT 窗口里校准；校准失败为 0 —— **已实现**（HV-042/AMD 片 A） | 不阻断（同 AMD） |
| `cpu_arch_timer_program(dl)` | 把本 pCPU 的物理定时器编程到截止时间（已过去的立即触发，`~0` 停止） | 只有 `hv_timer.c`（add 时队首变化、expire 结束） | 中断屏蔽、本 pCPU | 直接写 `CNTHP_CVAL/CTL`（HV-051 删掉扫描之后；被挡住 vCPU 的唤醒也是队列上的定时器） | LAPIC 一次性模式：每次写 LVT（AP 上原本屏蔽）与 TSC → LAPIC 计数换算（`lapic_tsc_to_count`，钳到 [1, 2³² − 1]）—— **已实现**（HV-042/AMD 片 A）；TSC-deadline 路径没有（TCG 不支持，等真机） | 不阻断（`IA32_TSC_DEADLINE`） |
| `cpu_arch_map_ram(pa, len)` / `cpu_arch_unmap_ram(va, len)` | 为一次访问把 guest RAM `[pa, pa + len)` 映射进来，用完 unmap；NULL = 现在不能映射（HV-038） | `vm.c` 启动镜像拷贝、`vm_lifecycle.c` 的 `vm_restart`、arm64 ISV=0 取指、`debug/sbuf.c` 登记时读头 | 本 pCPU；同一 pCPU 下一次 map 之前必须先 unmap；不迁移 | 本 pCPU 的窗口 `L1[256+cpu]`，2 MB 块，RW、XN，最大 1 GB；unmap 时清表项并 `tlbi vae2is` | 恒等映射，返回 pa（`shortcut:`，NX/SMEP 加固时改成窗口） | 同 AMD |
| `cpu_arch_map_ram_slot(slot, pa, len)` / `cpu_arch_unmap_ram_slot(slot)` | 长期映射 guest RAM `[pa, pa + len)` 到槽 `slot`，所有 pCPU 同一地址，直到 unmap；pa 页对齐、`0 < len ≤ CPU_RAM_SLOT_SIZE`（128 KB）、`slot < CPU_RAM_SLOTS`（16）且槽空闲，否则 NULL（HV-032） | 只有 `debug/sbuf.c` 的 `sbuf_setup`（`HC_SETUP_SBUF`，Service VM 的 pCPU） | 调用方持该槽的锁，unmap 时保证没有 pCPU 还在用这个槽 | 共享的 `L1[256+NR_CPUS]` → 一张 L2 → 一张 L3（16 槽 × 32 页），4 KB 页，Normal WB、RW、XN；unmap 清整槽并逐页 `tlbi vae2is` | 恒等映射，返回 pa，同 `cpu_arch_map_ram` 的 `shortcut:` —— **已实现**（`arch/x86/common/cpu.c`） | 不阻断（同 AMD；以后有 EL2 式的 host 页表时改为固定 VA 区） |
| `cpu_arch_dcache_clean(p, len)` | 让本 pCPU 写入 `[p, p + len)` 的数据对关着缓存的读者可见，并丢掉缓存里的副本（HV-047） | `vm_lifecycle.c` 的 `vm_restart`：清零分区、拷回启动镜像之后，guest 关着 MMU 启动 | 持该 VM 的生命周期锁；中断屏蔽 | 按 `CTR_EL0.DminLine` 逐行 `DC CIVAC`，再 `DSB SY` —— **已实现**（`arch/arm64/cpu/cpu.c`） | 缓存一致，空实现 —— **已实现**（`arch/x86/common/cpu.c`） | 同 AMD |

## VM / vCPU 钩子（`include/vm.h`）

| 钩子 | 语义 | 调用方 / 上下文 | 锁 / 前置 | ARM | AMD（SVM/NPT） | Intel（VMX/EPT） |
|---|---|---|---|---|---|---|
| `vm_arch_create(m)` | 建 VM 的二级地址转换与 VM 级 arch 状态；失败则槽位保持 EMPTY、所有 vCPU OFF（HV-045 起取代 `vm_arch_init`，ADR-0037） | `vm_lifecycle.c` 的 `vm_create`（启动时 `vm_init` 对每个配置槽调用） | 持 `m->lc_lock`；VM 不运行 | Stage-2（RAM + 授权设备窗口 + io_req 页）、VMID | NPT 根表、ASID —— **部分实现**（HV-052、HV-045/AMD）：NPT 取自通用表页池（4 级、每级 U = 1），只映射 VM 的 RAM、2 MB 页（`svm/npt.c`）；ASID = `vmid`，与槽位静态绑定，同 ARM 的 VMID；失败时已取的页全部还回；4 KB 页与编辑归 HV-046/AMD；RAM 覆盖 APIC 页或 I/O APIC 页（`0xFEC00000`，HV-042/AMD D）时拒绝；静态 Linux VM（`bootinfo_ipa` ≠ 0）先由 `x86_boot_build` 从 QEMU 暂存在其 RAM 里的 bzImage 写出内核、`boot_params`、e820、命令行与 ACPI 表，镜像缺失或放不下即拒绝（HV-054 L1；复位不重建，L3 定） | 不阻断（EPT + VPID；ACRN `ept`） |
| `vm_arch_destroy(m)` | 撤销 `vm_arch_create`：拆二级页表、回收硬件 VM 标识、失效；返回非 0 时什么都没变（ADR-0037） | `vm_destroy` | 持 `m->lc_lock`；VM 已暂停且静默或从未启动 | Stage-2 整体拆除（含根页，全部还回表页池），持表锁、用该 VMID 自己的 VTTBR `isb` 后 `TLBI VMALLS12E1IS`；VMID 与槽位静态绑定（HV-045/ARM） | NPT 拆除（含根页，持表锁还回页池）—— **已实现**（HV-045/AMD，`svm.c`）；ASID 不回收（静态绑定），旧化身的 TLB 项由该 vCPU 下次 `vcpu_arch_load` 的 `TLB_CONTROL` = 1 在其绑定的 pCPU 上刷掉；VM 数超过 ASID 数或 vCPU 可迁移时需要代际号 | 不阻断（EPT 拆除、VPID 回收、`INVEPT`） |
| `vcpu_arch_destroy(v)` | 清掉 vCPU 的 arch 状态，使它能再次复位（ADR-0037） | `vm_reset`、`vm_destroy` | 持 `m->lc_lock`；vCPU 不运行 | 清零 GPR / SP / ELR / SPSR、EL1 状态、FP/SIMD、CNTV / CNTP 影子；vGIC LR 与挂起位在下次全新装载时由 `vgic_init` 重置（通用层把 vCPU 标为未运行）；保留 `vttbr_el2` 与 `spi_lock` | 清 VMCB、AVIC 页 —— **已实现**（HV-052、HV-045/AMD）：清 VMCB、GPR 与 FXSAVE 区，`svm.c`；AVIC 不用；HV-042/AMD C：持该 vCPU 的定时器锁 `hv_timer_del` 并清 vLAPIC（被暂停 VM 的定时器回调仍会在属主 pCPU 上跑） | 不阻断（`VMCLEAR`） |
| `vm_arch_devices_init()` | 把仿真的平台设备注册到每个 VM 自己的 MMIO 总线（XL-012），启动时一次 | `vm.c`，所有 VM 初始化之后 | 单核阶段 | vGICv3 的 GICD/GICR 区 | vIOAPIC MMIO（`0xFEC00000`）；vLAPIC 走 APIC 页拦截或 AVIC；PIO 设备挂每个 VM 的 PIO 总线（`pio_bus_register`，通用层，ADR-0006 HV-053 修订；16550 vUART 由 `dm/vuart.c` 注册）。**已实现**（HV-053；XL-021 起在 `common/vm_x86.c`）：每个 VM 的 vIOAPIC 挂在它的 MMIO 总线上（HV-042/AMD D，`common/vintr.c` 的 `x86_ioapic_mmio`）；`svm_x86` 测试构建另挂 MMIO 测试设备；vLAPIC（HV-042/AMD B1）不进总线，APIC 页在 NPF 谓词里直接分流到本 vCPU 的 `vlapic` | 不阻断（ACRN `vioapic`、`vlapic`） |
| `vcpu_arch_reset(v, cfg)` | 把启动 vCPU 置为 `cfg` 的复位/启动状态，并打印启动行（`SVM: launching VMID=…` / `[hv] Linux guest: VMID=…`，SVM 期望文件与 Linux gate 依赖它；XL-003/通用 起读 `cfg->arch`） | `vm_create`（启动时经 `vm_init`）与 `vm_reset`（运行期，片 B 起可达），vCPU0，持 `m->lc_lock` | vCPU 为 OFF | 启动协议寄存器（x0 = `cfg->arch.bootinfo_ipa`）、`HCR_EL2`、`VTTBR`、vtimer/CNTP 影子清零、启动行；vCPU0 时 `vgic_vm_reset` 把虚拟 GIC 的 guest 寄存器和 vITS 恢复到复位值（ADR-0037 规则 7 的 2026-12-12 修订），所以 `vm_reset` 要在 `ptdev_reset_vm` 之前调它（重新绑定按复位后的路由） | 初始化 VMCB：保存区 CR0/CR4/EFER、RIP = 入口、拦截位、`N_CR3` = NPT 根、ASID；x86 启动协议（`RSI` = boot_params） —— **已实现**（HV-052）：32 位平坦保护模式（Linux 32 位启动协议），拦截含 VMRUN / VMLOAD / VMSAVE / STGI / CLGI / IOIO / MSR，`svm.c`；vLAPIC 复位（B1），持定时器锁先 `hv_timer_del`（C）；vCPU0 复位时在锁里复位 VM 的 vIOAPIC（D：`vm_create` 与 `vm_reset` 都复位 vCPU0，virq 线状态保留） | 不阻断（ACRN `init_vmcs`） |
| `vcpu_arch_load(v)` | 把从未运行过的 vCPU 装到本 pCPU 并清掉前一个驻留者的 guest 状态 | `sched.c`，`launched == false` 的切入 | 中断屏蔽；`cur_vcpu` 已指向 `v` | VMPIDR/HCR/VTTBR，`SCTLR_EL1 = 0`，TLB/I-cache 刷新，vGIC 清空，vtimer/CNTP 清零，FP 清零 | 清 VMCB clean 位（无 clean 特性时恒为 0），`TLB_CONTROL`：有 FlushByAsid 刷本 ASID（3），否则全部刷新（1）（HV-048：TCG 没有 FlushByAsid），`VMLOAD` 段状态，FPU 清零 —— **已实现**（HV-052）：`TLB_CONTROL` = 1（TCG 无 FlushByAsid），FXRSTOR，`svm.c` | 不阻断（`VMCLEAR` + `VMPTRLD`，首次 `VMLAUNCH`） |
| `vcpu_arch_run(v)` | 进入 guest；在需要调用方处理的退出时返回 | `sched.c` 调度循环 | 中断屏蔽；`v` 已 load/resume | 按本 pCPU 队列是否为空决定 `HCR_EL2.TWI`（HV-034：独占时 WFI 不陷入），保存 `hv_ctx` 后 `eret`；退出经向量表，必要时 `hv_restore` 回到调用方 | `VMRUN` 循环（`VMSAVE`/`VMLOAD` host 状态），`#VMEXIT` 后自然回到 C —— **已实现**（HV-052）：`CLGI; STI; VMLOAD; VMRUN; VMSAVE; VMLOAD host; CLI; STGI`（`svm/svm_run.S`），每次退出都回 `sched_loop`；NPF：最终 GPA 不存在、不是取指、且在本 VM 的 MMIO 总线上 → 取指（guest 四级页表）+ 解码（`common/instr_emul.c`，移植 ACRN）+ 分发（HV-053）；其余打印 GPA 与错误码后停 vCPU（HV-046/AMD）；IOIO 退出分发到 PIO 总线（HV-053）。HV-042/AMD B1：APIC 页（`0xFEE00000`）的 NPF 在总线之前分流到本 vCPU 的 vLAPIC；每次 `VMRUN` 前 flush（EVENTINJ 或 `V_IRQ` + VINTR 窗口，写回 `V_TPR`），退出后把 `V_TPR` 折回 TPR；VINTR 退出只回到下一次 flush | 不阻断（`VMLAUNCH`/`VMRESUME`，退出到 host RIP） |
| `vcpu_arch_put(v)` | 真正切走时保存 `v` 的 arch 状态 | `sched.c`，`v != next` 且 `v` 为 RUNNABLE/BLOCKED_IO | 硬件仍属于 `v`；随后必有 resume/load | vGIC 影子、EL1 寄存器、FP、CNTV（置 IMASK）、CNTP | `VMSAVE`（FS/GS/TR/LDTR/KernelGSBase/STAR…）、XSAVE —— **已实现**（HV-052）：FXSAVE（只给 guest FXSAVE，CPUID 隐去 XSAVE）；VMSAVE 每次退出已做；vLAPIC 定时器不随 put 保存，留在亲和 pCPU 的 `hv_timer` 队列上（HV-042/AMD C，ADR-0041 规则 6） | 不阻断（XSAVE、VMCS 外的 MSR） |
| `vcpu_arch_resume(v)` | 已运行过的 vCPU 重新进入本 pCPU：只恢复，不清空 | `sched.c`，`launched == true` 的切入 | 中断屏蔽；`cur_vcpu` 已指向 `v` | 恢复 vtimer/CNTP、VTTBR、EL1、FP、vGIC，排空待投 SGI | `VMLOAD`、XRSTOR —— **已实现**（HV-052）：FXRSTOR；ADR-0033 的 flush（EVENTINJ / VINTR 窗口）不在这里，在 `vcpu_arch_run` 每次 `VMRUN` 前（HV-042/AMD B1） | 不阻断（`VMPTRLD` + `VMRESUME`） |
| `vcpu_arch_block(v)` | 不切走地保存状态，vCPU 即将 BLOCKED；自身唤醒源保持有效 | arch 内部：WFI 退出、PSCI `CPU_SUSPEND` | `v` 在自己的 pCPU 上，状态将变 BLOCKED | 同 put 但 vtimer 不屏蔽（它是唤醒源） | `HLT` 拦截；保存状态；guest LAPIC timer 截止时间交给 host 定时器 —— **已实现**（HV-052）：FXSAVE；HLT 时 vLAPIC 有可投向量且 IF = 1 就不阻塞（B1）；唤醒源：vLAPIC 定时器（HV-042/AMD C，本 pCPU 的 `hv_timer` 回调，guest IF = 1 且有可投向量才唤醒）；vCPU 间 IPI（B2，同一谓词 `irq_wakeable`；`VCPU_EV_BLOCK` 之后再查一次，兜住发送方读到 RUNNING 的竞争）；vIOAPIC 设备线（D，同一投递函数） | 不阻断（HLT exit；ACRN `vcpu_make_request` 唤醒） |
| `vm_arch_virq_route(m, virq)` | 共享线 `virq` 能到达的一个 vCPU（arm64：它现在指向的那个）；不是本架构的共享线则 NULL；arch 可按自己的控制器投给别的 vCPU（x86：RTE，可多个）（ADR-0033） | `common/irq/virq.c`，任意 pCPU，认领与每次投递前 | 不持 `virq` 锁也可；只读 | SPI 32..1019 → guest `GICD_IROUTER` 指的 vCPU（`vgicd_spi_target`；IRM=1 或无此 vCPU → vCPU0） | vIOAPIC 引脚 0–23 可路由（返回 vCPU0 作 VM 的句柄），其余 NULL；目标由 raise 按 RTE 定（逻辑目标可多个） —— **已实现**（HV-042/AMD D；XL-021 起在 `common/vintr.c`） | 不阻断（ACRN `vioapic` RTE 路由） |
| `vcpu_arch_virq_raise(v, virq, flags)` | 在 `v` 所在 VM 里把共享线 `virq` 置为 pending（arm64：`v` 的中断控制器；x86：RTE 指的 vCPU）；远端目标则 kick | `common/irq/virq.c`（vuart、`HC_VM_IRQLINE`、PTDEV），任意 pCPU | 调用前已释放 `virq` 锁与 vuart 锁；不得睡眠 | 置 `spi_pend`，本核 `vgic_flush`，远端 kick 后由目标核 flush 进 LR1–LR3；`flags` 带 `VIRQ_RAISE_RESAMPLE`（软件电平线）时先在 VM 的 `vgicd.resample` 置位，flush 给它的 LR 置 EOI 位，guest deactivate 后在 flush 里报回 `virq_eoi`（HV-042/ARM-b） | 按 RTE 取向量，置 vLAPIC IRR + kick（`flags` 带物理中断时走 AVIC/直通） —— **已实现**（D）：vIOAPIC 锁内 `vioapic_raise`（屏蔽、remote IRR、投递模式），锁外与 B2 的 IPI 共用 `deliver_ipi`（BLOCKED 且可唤醒才唤醒，RUNNING 且不是本 pCPU 当前 vCPU 才 kick）；`flags` 忽略（无直通）；电平线的 EOI 经 vLAPIC 的 EOI 广播回 `virq_eoi` | 不阻断（vLAPIC IRR；APICv 时 posted-interrupt 描述符） |
| `vm_arch_ptdev_bind(m, phys, virt, level)` / `vm_arch_ptdev_unbind(m, phys, virt)` | 让物理源 `phys` 投到 `m` 的线 `virt`（配置、按线的目标 vCPU 路由、使能），不能直通则 -1；unbind 静默物理源 | `common/irq/ptdev.c` 的 assign / release，任意 pCPU；HV-048 起也在 `vm_reset`（`ptdev_reset_vm`：unbind 后再 bind）与 `vm_destroy`（`ptdev_release_vm`）里调用 | 持 `ptdev_lock`；bind 失败则 assign 回滚、reset 释放该绑定；生命周期路径与 `HC_PTDEV_*` 还先持目标 VM 的生命周期锁 | 只收 SPI 32..1019；分发器影子记 `pt_phys[virt]`（供 HW=1 LR 与 IROUTER 改路由）；物理 GICD 组/优先级/ICFGR/IROUTER/使能；unbind = `ICENABLER` + 等 RWP + `ICACTIVER`（已确认但还在 `spi_pend` 里的会被放成软件 LR，不这样就永远 Active） | `common/vm_x86.c`（HV-019/AMD）：只收电平线（PCI INTx），边沿返回 -1；`common/ioapic.c` 编程 RTE（固定投递、物理目的、电平、低有效、向量 0x30 + 引脚，目的为 VM 的 vCPU0 所在 pCPU）并解除屏蔽；unbind 屏蔽 RTE。物理中断到达时 `lapic.c` 先屏蔽引脚再 EOI LAPIC | 不阻断（ACRN `ptirq_intx_pin_remap` / `remove_intx_remapping`） |
| `vm_arch_ptdev_eoi(m, phys)` | `m` 的 guest 已 EOI 它的直通电平线：让物理源 `phys` 可以再次中断（绑定被释放时**不**调用：由 `vm_arch_ptdev_unbind` 静默物理源，同 ACRN 移除映射时屏蔽引脚） | `common/irq/ptdev.c`（经 `virq_eoi`），任意 pCPU | 持 `ptdev_lock`（HV-019/AMD 起，与 bind / unbind 相同：与释放并发时，已静默的源不会再被打开），不持 `virq` 锁 | 空：直通线走 HW=1 链接，guest 的 deactivate 已释放物理 SPI，vGIC 也不报这类 EOI | 解除 IOAPIC RTE 屏蔽（`x86_ioapic_mask(phys, false)`，HV-019/AMD；AVIC 下同；物理线在到达时被屏蔽） | 不阻断（ACRN `ptirq_intx_ack` → `ioapic_gsi_unmask_irq`） |
| `vm_arch_msi_bind(m, bdf, idx, k, addr, data, &paddr, &pdata)` / `vm_arch_msi_unbind(bdf, idx, k)` | MSI 槽 k（`ptdev.h`：x86 主机向量 `X86_VEC_MSI + k`、VT-d IRTE 24 + k、arm64 LPI 8192 + k）按 guest 对直通功能 `bdf` 向量 `idx` 写的消息 (addr, data) 投给 `m`：先确认消息可投递，再写重映射项 k（目标是目的 vCPU 所在 pCPU），给出设备要发的消息（绑定存续期间不变）；已绑定的槽再调一次只改重映射项；不可投递或没有重映射能力返回 -1，项 k 里什么都不留。unbind 清项 k，返回时已失效（ADR-0044） | `common/irq/ptdev.c` 的 `ptdev_msi_set / clear / release_dev`、`ptdev_release_vm`、`ptdev_reset_vm`；`pci_vdev` 的配置写与 MSI-X 表陷入，任意 pCPU，不在中断处理里 | 持 `ptdev_lock`（陷入路径还在外面持 `pci_vdev.c` 的 `vdev_lock`）；arch 的叶子锁在其内 | **桩**（MSI 直通/通用）：bind -1，unbind 空。/ARM：物理 ITS 的 `MAPD` / `MAPTI(BDF, idx, 8192 + k)` / `DISCARD` / `SYNC`，消息 = 门铃 IOVA + 向量号；`bdf` 是 guest 看到的 BDF（`pci_vdev.vbdf`），物理 ITS 用 `pt_pci_host_bdf` 换回的主机 BDF（HV-064/ARM-b） | **桩**（`common/vm_x86.c`，SVM 与 VMX 共用）。/AMD：解码 guest 消息、选目标 pCPU，经 `vendor.h` 的 `x86_iommu_msi` 写本设备 IRT 的项（32 位 IRTE，`RemapEn`、向量 `X86_VEC_MSI + k`）+ `INVALIDATE_INTERRUPT_TABLE`；设备消息 0xFEE00000 / 数据 = 下标 | 不阻断：/Intel 写全局 IRT 的 24 + k（SVT = 01、SID = BDF），设备消息用可重映射格式（ACRN `ptirq_prepare_msix_remap` → `dmar_assign_irte`） |
| `vcpu_arch_io_complete(v, value)` | 消费已完成的 io_req：读写回结果、跳过触发指令 | `hypercall.c` 的 `HC_IO_REQ_DONE`，Service VM 的 pCPU | `v` 为 BLOCKED_IO 且不在运行；之后 `sched_wake_io` | 读则写 `x[rt]`（rt = 31 丢弃），`ELR += 4` | **已实现**（HV-053；XL-021 起在 `common/vmexit.c`，经 `vendor.h` 访问函数读写 guest 状态）：查并清 `io_wait.active`（arm64 同形）；读则按退出时解码出的指令写回 GPR（`x86_insn_emulate`）；RIP 一律加解码长度，不用 nRIP（APM 只对指令拦截保存 nRIP，NPF 不是；TCG 也没有 NRIPS），REP STOS 未完则不动。校验都在退出时做，这里不会失败。DM-012/AMD 起端口 I/O、DM-006/AMD 起 MMIO 都会转发给 DM，完成时走这里（端口按宽度合并进 RAX）；同步 MMIO 用同一个完成函数 | 不阻断（VM-exit instruction length） |
| `vm_arch_mem_region(m, op, ipa, pa, len, prot)` | 改目标 VM 的二级映射（map/unmap/protect，4 KB 对齐，原子；MAP 的 `[pa, pa + len)` 物理连续）；`prot` 是中性的 `VM_MEM_*`（R/W/X + WB/DEVICE/WC，`<vm_mem.h>`，ADR-0034），UNMAP 为 0 | `hypercall.c` 的 `HC_VM_MEM_REGION`（通用层逐页翻译，PA 连续的一段调用一次 MAP） | 目标已暂停且 quiesced；arch 内部持全局页表锁 | `s2_attr_from_prot`：R/W → S2AP，缺 X → XN，WB/DEVICE/WC → Normal-WB / Device-nGnRE（恒 XN）/ Normal-NC（`HCR_EL2.FWB = 0`）；不做缓存维护（降为不可缓存前由调用方 clean+invalidate，ADR-0034）；Stage-2 编辑 + VMID 广播 TLBI | NPT 编辑（R/W/NX，PWT/PCD 选 host PAT 的 WB / WC / UC；每级 U = 1；2 MB 叶子按需拆分，ENOMEM 全有或全无）；有改动就给该 VM 各 vCPU 的 VMCB 置 `TLB_CONTROL`（有 FlushByAsid 为 3，否则 1），下次 `VMRUN` 生效 —— **已实现**（HV-046/AMD，`svm/npt.c`、`svm.c`）；不存在的设备 GPA 的 NPF 由 HV-053 分发到 MMIO 总线；与 APIC 页（`0xFEE00000`，HV-042/AMD B1）或 I/O APIC 页（`0xFEC00000`，D）重叠的 MAP / PROTECT 返回 EINVAL | EPT 编辑：与 NPT 共用 `svm/npt.c` 的 walker（拆分、ENOMEM 全有或全无相同），叶子格式 `vmx/ept.c`：R 恒置，W / X，WB（类型 6）/ 设备 UC + IPAT（恒无 X）/ WC（类型 1）；有改动就给该 VM 各 vCPU 记 `ept_stale`，下次进入前在绑定的 pCPU 上单上下文 `INVEPT` —— **已实现**（HV-046/Intel，`ept.c`、`vmx.c`）；EPT violation 无表项且被 MMIO 总线认领时走 `x86_exit_mmio`（HV-058） |
| `vm_arch_gpa2hpa(m, gpa, &pa)` | 只读地翻译目标 VM 的 GPA | `hypercall.c`（`HC_VM_GPA2HPA`、MEM_REGION 逐页翻译）；x86 `common/vmexit.c` 的 MMIO 取指（退出路径，本 VM 自己的 NPT，HV-053） | 目标可在运行（表只在暂停时改） | Stage-2 遍历 | NPT 软件遍历，持表锁 —— **已实现**（HV-046/AMD） | 不阻断（EPT 遍历） |
| `vm_arch_table_pages(&total)` | 二级页表池已用的页数，`*total` 为池的大小（未初始化时两者为 0） | `hv_shell.c` 的 `pools` 命令，控制台 pCPU | 无锁，读到的是近似值 | `stage2_pool_pages`：Stage-2 池（`s2_pool`）；SMMU 自己的池不计 | `npt_pool` —— **已实现** | `ept_pool` —— **已实现** |
| `vm_arch_dev_assign(m, dev)` / `vm_arch_dev_deassign(m, dev)` | HSM-009：把设备 `dev`（arm64：≤ `0xFFFF` 是 PCI BDF，HV-037/ARM，否则平台设备的 MMIO 基址；x86 的 BDF）交给 `m` / 收回运行期给的；返回 `VM_DEV_*`（ENODEV / EPERM 是 hypervisor 自己的 / EBUSY 已有主人 / EINVAL 拿不了） | `hypercall.c` 的 `HC_DEV_ASSIGN/DEASSIGN`，Service VM 的 pCPU | 持目标的 `vm_lc_lock`，目标为 CREATED（未运行）；x86 再取 `iommu_lock`（生命周期锁在前） | `guest/pt_mmio.c`：board 的 `BOARD_PT_MMIO_DEVS` 里按基址找，`BOARD_HYP_MMIO` 回 EPERM，任一 VM 的 `dev_win` 含它回 EBUSY；owner 表（`pt_lock`）+ Stage-2 MAP/UNMAP（GPA = HPA，Device-nGnRE），无 DMA 的设备。HV-037/ARM：BDF 交给 `guest/pt_pci.c` 的 `pt_pci_dev_*`：与静态 `pt_bdf` 同一套 `pt_check`（静态表点名的 EBUSY）、`iommu_assign`、BAR 进 Stage-2、`vdevs` 空槽，并给该 VM 注册 ECAM 窗口（最后一个功能走或 destroy 时撤）；deassign 先静默再拆 BAR 再 `iommu_release` | **已实现**（`common/vm_x86.c`）：`pci_pt_dyn_check`（静态表点名的、class 06xx / 0806 的拒）、`iommu_assign`（归属记录即 requester 表）、BAR 进 NPT、占 `vdevs` 空槽；deassign 先静默再拆 BAR 再 `iommu_release`；收有静态直通表的静态 VM 和 DM 拉起的 VM（后者的域跟着 Stage-2：attach 时遍历，之后 `HC_VM_MEM_REGION` 镜像） | 不阻断（VT-d 域 + EPT；ACRN `hcall_assign_pcidev` / `hcall_deassign_pcidev`） |
| `vm_arch_dev_quiesce(m)` | `m` 的设备停下：不再 DMA、不再中断，设备本身留给 `m`（reset）或随后被收回（destroy） | `vm_lifecycle.c` 的 `vm_reset`（在 `ptdev_reset_vm` 前）与 `destroy_locked`（在 `iommu_vm_release` 前：先停 DMA 再离开域） | 持 `vm_lc_lock`，VM 已暂停且静默 | 平台设备没有 hypervisor 知道的复位（owner 由 `vm_arch_destroy` 里的 `pt_mmio_vm_release` 清）；PCI 功能（HV-037/ARM）命令寄存器关 I/O / Memory / Bus Master、开 INTx Disable，清 sizing | **已实现**：每个 vdev 的命令寄存器关 I/O / Memory / Bus Master、开 INTx Disable，清 sizing 与 0xCF8 锁存；没有 FLR（q35 edu 没有） | 不阻断（同 AMD，加 FLR） |
| `vm_arch_reset(m)` | 固件为 `m` 保留的状态回到新开机的样子（RAM、vCPU、设备之外的部分） | `vm_lifecycle.c` 的 `vm_reset`（在 `vm_arch_dev_quiesce` 后、`ptdev_reset_vm` 前）；销毁不调，由 `vm_arch_destroy` 负责 | 持 `vm_lc_lock`，VM 已暂停且静默 | TEE 客户端（Service VM 不会走到这里；配置了 `arch.tee_client` 的 VM）先 `VM_DESTROYED` 再 `VM_CREATED`，OP-TEE 丢掉旧分区（会话、挂起的线程），中介层清槽（HV-034） | **已实现**：空（没有为 guest 保留状态的固件） | 不阻断（同 AMD） |
| `vm_arch_pmu_ok()` | 这颗 CPU 有可以直通给实时 VM 的 PMU（`vm_config.pmu`） | `vm_lifecycle.c` 的 `vm_set_affinity`（带 `HC_AFFINITY_PMU` 时）；ARM 的 `vm_arch_create` 也用它检查静态 VM | 无；在调用它的 pCPU 上判 | **已实现**：PMUVer 有效（不为 0 或 0xF）且 `PMCR_EL0.N` 不为 0；假定各 pCPU 的 PMU 相同（`shortcut:`） | **已实现**：恒为假（还没有 PMU 直通，`--pmu` 被拒） | 同 AMD |

## IOMMU 钩子（`include/iommu.h`，[ADR-0043](../adr/0043-arch-iommu-dma-isolation.md)）

调用方都是 `common/mm/iommu.c`，持 `iommu_lock`，不在中断处理里；`iommu_arch_present` 例外，不持锁。域按 VM 分，开始是空的。

| 钩子 | 语义 | 调用方 / 上下文 | 锁 / 前置 | ARM | AMD（AMD-Vi） | Intel（VT-d） |
|---|---|---|---|---|---|---|
| `iommu_arch_present()` | IOMMU 已启用，且没有接上的请求方一律被挡住（三家启用后的默认都是不翻译，后端要先改成挡住）；false 时一切直通被拒绝 | `iommu_assign` 开头，任意 pCPU | 不持锁 | `iommu/smmuv3.c`（HV-028/ARM，`CONFIG_ARM_SMMUV3`）：板级 `BOARD_SMMUV3_BASE` 上的一个 SMMUv3；ID 寄存器要有 Stage 2、AArch64 小端表、4 KB 粒度、40 位输出、一致性访问；两级流表（还要 `IDR0.ST_LEVEL`）的 L1 描述符全部无效、即全部终止后再启用（HV-064），`GBPA.ABORT` 也置上；没配这个选项时是 vm.c 里的 stub：false | `svm/amd_iommu.c`：IVRS 里只有一个 IOMMU、段 0；65536 项设备表全部挡住后再启用（`x86_iommu_init`，HV-028/AMD） | 不阻断（ACRN `init_iommu` / DMAR） |
| `iommu_arch_map(m, gpa, pa, len)` / `iommu_arch_unmap(m, gpa, len)` / `iommu_arch_unmap_all(m)` | 在 `m` 的域里读写映射一段 RAM（设备可能已接上：后端失效它缓存的）；撤一段（整页、已映射，不拆块：失败 -1）；清空域并释放表 | assign（VM 的第一个设备，先于 attach；静态 VM 一段、post-launched VM 按 Stage-2 逐段；失败则 unmap_all 回滚）；post-launched VM 的 `HC_VM_MEM_REGION` MAP / UNMAP 之后（`iommu_vm_map/unmap`，有设备接着时；失败则全部 detach 再 unmap_all）；release / destroy（最后一个设备 detach 之后） | 持 `iommu_lock`；unmap_all 时 `m` 没有设备接着 | 每 VM 一份 Stage-2 表，格式与 CPU 的相同（`s2_table.c`，自己的页池），S2VMID = VM id + 1；map / unmap 改了表就 `CMD_TLBI_S12_VMALL` + `CMD_SYNC`；unmap_all 先同样失效再释放 | 每 VM 一份 4 级 v1 I/O 页表（`svm/amdvi_tbl.c`，自己的页池），域 ID = VM id + 1；map / unmap（`amdvi_pt_unmap`，不拆 2 MB 叶）后 `INVALIDATE_IOMMU_PAGES`；unmap_all 先 `INVALIDATE_IOMMU_PAGES` + `COMPLETION_WAIT` 再释放；不与 NPT 共用（格式不同）。VT-d（`vmx/vtd.c`）：`npt_unmap(&vtd_fmt)`，map / unmap 后刷表并全局失效 IOTLB | 不阻断（ACRN 用 EPT 当二级页表；本工程各自建表，ADR-0043） |
| `iommu_arch_attach(m, dev)` / `iommu_arch_detach(dev)` | 把请求方 `dev` 指向 `m` 的域 / 挡回去；返回时已生效；attach 失败时 `dev` 仍被挡住 | assign / release、`iommu_vm_release`（`vm_destroy`） | 持 `iommu_lock`；attach 前域已填好 | attach 先写 STE 的 qword 1–7（abort 时被忽略）、最后写 qword 0（`Config` = S2 only，翻译在这一步打开，`S2R` 记录故障）；detach 只写 qword 0 回 abort；两者都发 `CMD_CFGI_STE` + `CMD_SYNC`，等待失败或超时就停机。某组 64 个 StreamID 第一次 attach 时从表池取一页 L2、全写 abort、再发布 L1 描述符并 `CMD_CFGI_ALL`；池空或超出 `SIDSIZE` 返回 -1（HV-064） | attach 先写 DTE 的高三个 qword、最后写 qword 0（翻译在这一步打开）；detach 先写挡住的 qword 0；两者都发 `INVALIDATE_DEVTAB_ENTRY` + `INVALIDATE_IOMMU_PAGES`（attach 用新域，detach 用旧域）+ `COMPLETION_WAIT`；等待超时就停机。已接上的 DTE 中止该设备的 MSI。拒绝 IOMMU 自己的 BDF | 不阻断（ACRN `move_pt_device`） |
| `iommu_arch_msi_window(&iova, &pa)` | 设备的 MSI 写必须经域到达的那一页（arm64：ITS 门铃），页对齐；false：MSI 不经 DMA 页表（ADR-0044） | `iommu_assign`：VM 的第一个设备，映射（或镜像）RAM 之后、attach 之前；映射失败同 RAM 映射失败（`unmap_all`，拒绝） | 持 `iommu_lock` | **桩**（MSI 直通/通用，`guest/vm.c`）：false。/ARM：本 VM 的 vITS `GITS_TRANSLATER` 所在页 → 物理 ITS 的同一页 | false（`common/vm_x86.c`，长期如此：x86 的 MSI 是对 0xFEExxxxx 的中断请求，由中断重映射处理） | 同 AMD |

`iommu_fault(dev, addr, write)` 是反方向的入口：arch 的故障处理调用它，不能在上面的钩子里调用。AMD-Vi 在 pCPU0 上用 100 Hz 定时器轮询事件日志，SMMUv3 用同样的方式轮询 event 队列（`F_TRANSLATION` … `F_PERMISSION`），都在中断上下文里调用它，此时不持任何锁。

## 调用顺序契约（XL-014，[H-214](https://linear.app/jamestam/issue/H-214)）

上表写的是每个钩子单独的语义；下面几条是通用调度路径调用它们的**顺序**，三家后端都可以依赖。
`make host-test` 的 `hook_contract_test` 在真实的 `sched_loop` 与 `hypercall_dispatch` 上检查这几条（时间片是队列里唯一的定时器，所以第 5 条在测试里表现为每次 run 前一次编程）；
共享的 fake（`tests/host/fake_arch.c`）对每次调用都断言其中的单次条件，`sched_test` 与 `pause_confirmation_test` 也用这一份 fake。

```mermaid
sequenceDiagram
    participant L as sched_loop
    participant H as arch 钩子
    L->>H: vcpu_arch_load(A)：自 CPU_ON 后第一次进入
    L->>H: cpu_arch_timer_program：新的时间片
    L->>H: vcpu_arch_run(A)
    Note over L,H: A 让出，B 在等
    L->>H: vcpu_arch_put(A)：切走（或暂停排除）时
    L->>H: vcpu_arch_load(B) / vcpu_arch_resume(B)
    L->>H: cpu_arch_timer_program
    L->>H: vcpu_arch_run(B)
    Note over L,H: B 让出，A 再次被选中
    L->>H: vcpu_arch_put(B)
    L->>H: vcpu_arch_resume(A)：此后每次切入都是 resume
```

1. 自 `CPU_ON`（或复位、重建）后第一次进入调 `vcpu_arch_load`；之后每次**切入**（选中的不是上一个 vCPU，包括暂停排除后的重新进入）调 `vcpu_arch_resume`。
   自身重选（单独让出后又被选中）和 RUNNING 快路径（无状态变化的回卷）既不 load 也不 resume，直接 `vcpu_arch_run`：每次进入都要做的恢复不能放在 resume 里。
2. `vcpu_arch_put` 在切走时调用，也在暂停排除时调用（`sched_pause_exclude` / 暂停安全点：不切换，只把它存回内存）；自身重选时不调。
   只 put 当前占着硬件的 vCPU，且它是 RUNNABLE 或 BLOCKED_IO；put 之后这个 vCPU 再运行之前必有一次 load 或 resume。
3. 已经 BLOCKED 的 vCPU（arch 的 block 路径已保存）不再 put；OFF 的也不 put。
4. `vcpu_arch_io_complete` 在 vCPU 仍是 BLOCKED_IO、`io_wait.active` 为真时调用，之后才唤醒它（`sched_wake_io`）；钩子负责清 `io_wait.active`。
5. 每次选中后进入 guest 前都重新武装时间片的 `hv_timer`（`cpu_arch_timer_freq()` 为 0 时不武装）；硬件定时器只在队首变化时经 `cpu_arch_timer_program` 重编程，
   所以与其他 hv_timer（ARM 的 vtimer 唤醒、AMD 的 vLAPIC 定时器）共存时，并非每次 run 前都调这个钩子。RUNNING 快路径沿用原来的截止时间。

## 维护规则

- 新钩子：在 `include/cpu.h`、`include/vm.h` 或 `include/iommu.h` 声明，x86 同时给出实现（还没有 AMD 实现时，在 `arch/x86/common` 写一个注明票号的空实现），本表加一行，
  AMD 列不得为空。
- 钩子签名变化由对应票负责（XL-010 ABI、HV-042 virq、HV-045 VM 生命周期），同时更新本表。
