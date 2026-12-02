# HV-048：AMD SVM / NPT 可行性 spike —— 计划

> 2026-12-02。关卡①评审 approve with changes（2 blocker、3 major、4 minor），已并入下文“关卡①修订”。Linear [H-212](https://linear.app/jamestam/issue/H-212)（批次 AMD-Feasibility），票面时间盒 **10 个工作日，到期即止**。
> 前提：[ADR-0032](../../adr/0032-multi-arch-targets-and-selection.md)（AMD 第二）、[钩子契约表](../../reference/arch-hook-contract.md)
> （HV-044，现为 24 个钩子；票面写 21 个，是建票时的数）、[ADR-0034](../../adr/0034-arch-neutral-hypercall-abi.md)（XL-010）、
> [ADR-0033](../../adr/0033-generic-virq-core.md)（HV-042）、[ADR-0041](../../adr/0041-generic-hv-timer-deadline-queue.md)（HV-047）。

## 要回答的问题

1. 开发机（Intel i5-13400）上能不能跑 AMD SVM：嵌套 KVM-AMD 不可能（宿主是 Intel）；QEMU 9.2.4 的 TCG 列出了 `svm`、`npt`——
   **实测**它们够不够用（VMRUN、#VMEXIT、NPT、ASID、VMMCALL），以及启动 / 往返要多久。
2. 24 个 arch 钩子在 SVM 上逐个怎么实现、哪里写不出来（差距清单）。
3. XL-010（hypercall ABI）、HV-042（virq 核心）、HV-047（hv_timer）要不要改。

## 做什么（最小可证伪的程序）

`spikes/svm/`（不进 `hypervisor/`、不进 `make test`；`make spike-svm` 构建并在 QEMU TCG 上跑一次，打印结果）：

1. **启动**：Multiboot 1 头（QEMU `-kernel` 直接装 ELF），32 位入口 → 建恒等映射页表（前 1 GB，2 MB 大页）→ 开 PAE / `EFER.LME` / 分页 → 64 位 C。
   串口 0x3F8 打印。
2. **SVM 前置**：CPUID `8000_0001` ECX.SVM、`8000_000A`（EDX.NP、EAX 修订、EBX ASID 数、EDX.NRIPS）；`VM_CR.SVMDIS` 为 0；
   置 `EFER.SVME`；`VM_HSAVE_PA`（MSR `C001_0117`）指向一页。
3. **VMCB 与 guest**：guest 直接在 64 位长模式启动（VMCB 状态区设 CR0.PG/PE、CR4.PAE、EFER.LME/LMA/SVME 之外的位、CS.L=1 的段属性、
   guest 自己的恒等页表、RIP、RSP）；控制区拦截 `VMMCALL` 与 `HLT`；ASID = 1；`NP_ENABLE` = 1，`N_CR3` 指向**嵌套页表**：只映射
   guest 的 2 MB 区域（GPA → 另一块 HPA，不是恒等，证明 NPT 真在翻译）。
4. **guest 程序**（几条指令）：往自己 RAM 写一个计数；`VMMCALL`（rax = 序号）× N 次；然后访问一个**没有**嵌套映射的 GPA。
5. **host 循环**：VMRUN → 读 `EXITCODE`：`VMMCALL`（0x81）→ 计数、按 `nRIP`（有 NRIPS）或 RIP + 3 前进、再 VMRUN；`NPF`（0x400）→
   打印 `EXITINFO1/2`（错误码与 GPA）并结束；其他 → 打印并结束。最后在 host 侧读回 guest 写的计数（经 HPA），证明 GPA→HPA 映射正确。
6. **计时**：QEMU 从启动到第一行输出、N 次 VMMCALL 往返的平均周期（`rdtsc`，TCG 下只作相对参考）。

## 关卡①修订（优先于上文）

评审的只读探测：宿主 CPU 没有 `svm`，嵌套 KVM-AMD 不可能，只能 TCG；`qemu64,+svm,+npt` 不报警，而 `nrip-save`、`vmcb-clean`、
`flushbyasid`、`decodeassists`、`tsc-deadline` 都报 “TCG doesn't support requested feature”。

1. **装载（blocker）**：QEMU 的 Multiboot 装载器拒收 `EM_X86_64` 的 ELF。做法：64 位链接后 `objcopy -O elf32-i386` 出给 `-kernel` 的
   映像；Multiboot 头不置 bit 2（视频模式）；`boot.S` 自带 GDT（含 64 位代码段）与栈（Multiboot 入口状态两样都不给）。
2. **VMCB（blocker）**：拦截 `VMRUN`（不拦截则 VMRUN 以 `VMEXIT_INVALID` 失败）、`VMMCALL`、`HLT`、`SHUTDOWN`（0x7F，免得 guest 三重
   故障把整台 QEMU 复位）。guest 的 EFER 映像 = `LME | LMA | SVME`（SVME = 0 是非法状态）。段属性用压缩的 12 位格式：CS = `0x029B`
   （类型 B、S、P、L = 1、D = 0），SS / DS / ES 有效，CPL = 0，DR7 = `0x400`。`G_PAT` = `0x0007040600070406`（NP 打开时使用）；CR0 =
   `PE | PG | NE`，CR4.PAE；`TLB_CONTROL` = 1（全部刷新；3 / 7 要 FlushByAsid，TCG 没有）；clean bits = 0；VMCB 与 HSAVE 页 4 KB 对齐、
   用物理地址。VMRUN 只换 RAX 等 VMCB 里的状态，其余通用寄存器要一个小汇编包装（`CLGI`、保存被调用者保存的寄存器、`VMRUN`、`STGI`）；
   VMMCALL 的序号从 `VMCB.RAX` 读。
3. **NPT 与 guest 页表（major）**：NPT 每一级都要 **U = 1**（嵌套遍历按用户访问算），格式同长模式 4 级。guest 的 CR3 与它的 PML4 / PDPT / PD
   里都是 GPA，必须放在映射的 2 MB 窗口里、由 host 经 HPA 写好；guest 代码按它的 GPA 链接或位置无关。探测用的未映射 GPA 要被 guest 自己
   的页表覆盖（否则是 guest #PF 而不是 NPF）。期望：`EXITINFO1` 的 P = 0、W 随访问、bit 32（最终 GPA 翻译）= 1、bit 33 = 0；
   `EXITINFO2` = 出错的 GPA。
4. **TCG 的已知限制（major）**：没有 NRIPS——RIP + 3（`0F 01 D9`）就是实际路径；没有 DecodeAssists、FlushByAsid、VMCB clean、TSC-deadline；
   TCG 也不做硬件那样完整的 VMCB 一致性检查——“TCG 上能跑”不等于“真机上能跑”。spike 内重新做 CPUID 探测确认，不靠假设。报告的
   证据分三类：**TCG 已证** / **TCG 不可测（要 AMD 机器）** / **仅纸面**。
5. **钩子差距清单不能夸大（major）**：spike 只触及约 7 个钩子（`cpu_arch_init`、`vm_arch_create`（NPT + ASID）、`vcpu_arch_reset`、
   `vcpu_arch_run`、`vm_arch_gpa2hpa`、`vm_arch_mem_region` 的一部分、`vcpu_arch_io_complete` 的 RIP 前进），其余约 17 个（LAPIC / IOAPIC、
   INIT-SIPI、直通、virq、put / resume / block 等）是纸面——报告开头先列出这个划分。已知要写进报告的修正：契约表 `vcpu_arch_io_complete`
   一行把 nRIP 归给 DecodeAssists，实为 NRIPS，且 NPF / MMIO 退出不可靠地给 nRIP，需要指令解码器（ACRN `instr_emul`）；
   `vm_arch_mem_region` 与 `vcpu_arch_load` 假设了 FlushByAsid，要有“全部刷新 / 换新 ASID”的回退；HV-047（ADR-0041）的 x86 用 TSC-deadline，
   TCG 不支持——LAPIC 一次性模式回退已写，标为“TSC-deadline 要真机”；HV-042 的 V_IRQ / EVENTINJ 路径 spike 不触及，标为纸面（有余时间
   再加一个 EVENTINJ 测试）。
6. 证明加强：给“恒等 HPA”填一个已知图样，guest 写过之后检查它没变。
7. 计时只留墙钟运行时间（TCG 的周期数对 AMD-Core 没有意义）。
8. 构建与运行：`$(CROSS_COMPILE_x86)gcc`（与 `test-x86-stub` 一致），`-fno-pie -no-pie -fno-stack-protector -mgeneral-regs-only -mno-red-zone
   -ffreestanding -nostdlib -static`；`qemu-system-x86_64 -accel tcg -cpu qemu64,+svm,+npt -nodefaults -serial stdio -device isa-debug-exit`，
   让运行以退出码结束而不是挂着。
9. 解释写成决定：票面“从长模式启动 hypervisor”在 spike 里是“启动一个独立程序”，不并入 `hypervisor/`（AMD-Core 的事）。

## 交付

- `spikes/svm/`：`boot.S`（Multiboot + 进长模式）、`svm.c`（检测、VMCB、NPT、循环）、`linker.ld`、`README.md`（怎么跑、期望输出）；
  `Makefile` 加 `spike-svm`（用宿主 `gcc` / `x86_64-linux-gnu-gcc`，`-ffreestanding -mno-red-zone -nostdlib`）。
- 报告 `docs/reports/2026-12-xx-hv048-svm-spike.md`：实测结论（TCG 能否撑住、时延）、**24 个钩子的差距清单**（逐个：SVM 怎么做、
  spike 是否已证、缺什么）、对 XL-010 / HV-042 / HV-047 的修正项（或“无需修正”加理由）、AMD-Core 是否需要 AMD 机器的建议。
- 钩子契约表的 AMD 列按实测修订（纸面 → 已证 / 待证）。

## 不做

Linux guest、进 gate、宣称支持 AMD、并入 `hypervisor/arch/x86`（AMD-Core 的事）、SMP（次核）、中断虚拟化（vLAPIC / AVIC）、IOMMU。

## 设计模式

spike 不引入结构：一个文件一个循环，故意不套用 `hypervisor/` 的钩子框架——它的产物是“钩子能不能这样实现”的证据，而不是实现本身。

## 风险与到期处理

- TCG 的 SVM 实现可能缺 NRIPS、Decode Assists、某些 NPT 细节：缺什么就记什么（这正是要回答的问题），不绕。
- 10 个工作日（至 2026-12-15）到期即止：做到哪算哪，未完成的问题写进报告的“未证”栏，并给出 AMD 机器的建议。
