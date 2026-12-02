# HV-052：SVM vCPU 运行基座 —— 设计

> 日期：2026-12-02。Linear [H-252](https://linear.app/jamestam/issue/H-252)（批次 AMD-Core 第三张）。
> 前置：XL-018（启动）、XL-019（SMP、LAPIC 定时器、kick）；证据：[HV-048 报告](../../reports/2026-12-02-hv048-svm-spike.md)。
> 时间盒：AMD-Core 迭代 3–5（到 2027-01-03）内，本票 ≤ 2 天。风险等级 **R3**（上下文切换、VM 隔离、TLB）。

## 目标

通用调度器在 x86 上跑 SVM guest：`vcpu_arch_run` 进 guest、处理退出、回到 `sched_loop`；guest 的 VMMCALL 进
`hypercall_dispatch`；两个 VM 共享一个 pCPU 时由 LAPIC 定时器按时间片抢占。

## 范围决定（架构师裁定，写进 H-252）

1. **最小静态 NPT 与 VMCB 复位在本票。** 票面把 NPT 根与 VMCB 复位放在 HV-045/AMD，但那张票依赖本票，没有 NPT 根
   与 VMCB 就跑不了任何 guest。本票的 `vm_arch_create` 只建一张静态 NPT（每 VM 静态三页，2 MB 页，ASID = `vmid`），
   `vcpu_arch_reset` 填 VMCB。拆除、ASID 回收、页池化留给 HV-045/AMD，4 KB 页与编辑留给 HV-046/AMD。
2. **HLT 唤醒的验收移到 HV-042/AMD。** HLT 的三条路（有别人排队就让出，独自则 block）在本票实现，但 x86 还没有
   虚拟中断（vLAPIC 是 HV-042/AMD），没有东西会 `sched_wake` 一个 block 的 vCPU。场景只验 HLT 让出。
3. **guest 从 32 位平坦保护模式开始**（不开分页，同 Linux x86 的 32 位启动协议，HV-054 直接沿用）；测试 guest 自己
   建页表进长模式，这一路顺带验证 EFER 的 MSR 退出。
4. **I/O 端口全部拦截**（IOPM 全 1）：guest 不能直接碰 host 的 16550。IOIO 退出在 HV-053 之前当致命处理（停 vCPU）。
5. **guest FPU 只用 FXSAVE / FXRSTOR**（CPUID 对 guest 隐藏 XSAVE / AVX）。`ponytail:` guest 要 AVX 时改 XSAVE。

## 设计

```mermaid
sequenceDiagram
    participant L as sched_loop（通用）
    participant R as svm/svm.c vcpu_arch_run
    participant A as svm/svm_run.S
    participant G as guest
    participant I as common/lapic.c x86_irq
    L->>R: vcpu_arch_run(v)（IF = 0）
    R->>A: svm_run(vmcb_pa, &v->regs, host_save_pa)
    A->>A: CLGI；STI；VMLOAD guest
    A->>G: VMRUN
    G-->>A: #VMEXIT（VMMCALL / CPUID / MSR / HLT / INTR / …）
    A->>A: VMSAVE guest；VMLOAD host（GS 基址回到本核槽）；CLI；STGI
    R->>R: 按 EXITCODE 分发
    alt INTR（物理中断）
        R->>I: STI; NOP; CLI —— 收下挂起的中断
        I->>I: 定时器：sched_preempt_request()
    end
    R-->>L: 每次退出都返回；RUNNING 走快路径重进，状态变了由 loop 处理
```

1. **目录与选择**（ADR-0032 决策）：新目录 `arch/x86/svm/`；`arch/x86/Makefile` 引入 `X86 ?= svm`，`X86=vmx` 报错
   “not implemented”。`common/` 经 `x86.h` 的 `x86_virt_cpu_init()` 调后端，不直接认识 SVM。
2. **每核初始化** `x86_virt_cpu_init()`（BSP 在 `cpu_arch_init` 末尾，AP 在 `x86_secondary_main` 绑 GS 之后）：
   CPUID 8000_0001 ECX[2] 与 8000_000A（NP、NRIPS、ASID 数）；`VM_CR.SVMDIS` 为 1 就停机报错；`EFER.SVME`；
   本核 `VM_HSAVE_PA`；CR4 置 OSFXSR / OSXMMEXCPT；`VMSAVE` 到本核 host 保存页（此时 GS 基址已是本核槽）。
   BSP 打印 `x86: SVM on: NPT, <n> ASIDs, NRIPS <0|1>`。
3. **VMCB 与静态区**（`svm.c`）：`vmcb[NR_VMS][VCPUS_PER_VM]`、每核 `hsave` 与 `host_save` 页、共用的 MSRPM（8 KB）
   与 IOPM（12 KB），都 4 KB 对齐，物理 = 虚拟（恒等映射）。`struct vcpu_arch` 存 VMCB 指针与 512 字节 FXSAVE 区。
4. **`vcpu_arch_reset(v, cfg)`**：清 VMCB，控制区：拦截 INTR、NMI、SHUTDOWN、HLT、CPUID、IOIO_PROT、MSR_PROT、VMRUN、
   VMMCALL；`V_INTR_MASKING` = 1；ASID = `cfg->arch.vmid`；`NP_ENABLE`、`N_CR3`；`TLB_CONTROL` = 1。保存区：32 位
   平坦保护模式（CS 0x10 / 数据 0x18，基址 0，界限 4 GB），CR0 = PE | ET | NE，EFER = SVME，RFLAGS = 2，RIP =
   `cfg->entry`，RSI = `cfg->arch.bootinfo_ipa`，G_PAT 取上电值。打印 `SVM: launching VMID=<n> entry=<gpa>`。
5. **`vm_arch_create(m)`**：静态 NPT，把 `[mem_base, mem_base + mem_size)` 映射到 `ram_pa`，2 MB 页，每级 U = 1。
   要求两者 2 MB 对齐、整段落在同一个 1 GB 内，否则返回失败（`ponytail:` 注记，HV-045/AMD 换页池）。
   `dev_win`、io_req 页、peer RAM 窗口在 x86 上暂不映射（访问得到 NPF → 停 vCPU）。
6. **`svm_run`**（`svm_run.S`）：存 callee-saved，装 guest 的 14 个 GPR（RAX、RSP 在 VMCB），`CLGI; STI; VMLOAD;
   VMRUN; VMSAVE`，取回 GPR，`VMLOAD host_save; CLI; STGI`。`STI` 在 GIF = 0 下不会收中断，但让 VMRUN 时 host 的
   IF = 1：`V_INTR_MASKING` 下物理中断由 host 的 IF 管，这样 guest 里来的物理中断才会产生 INTR 退出（KVM 旧版同此）。
7. **`vcpu_arch_load / resume / put / block / destroy`**：load = `TLB_CONTROL` = 1，FXRSTOR 上电默认值；resume =
   FXRSTOR 本 vCPU；put / block = FXSAVE；destroy = 清 VMCB 与 GPR。host 编译为 `-mgeneral-regs-only`，FPU 寄存器
   在 guest 之间只在切换时换。
8. **退出分发**（每次退出处理完都返回 `sched_loop`；RUNNING 的 vCPU 走快路径重进）：
   - `VMMCALL`：RAX = 调用号，a1..a5 = RDI、RSI、RDX、R10、R8；`HC_GUEST_DONE` 打印
     `[hv] SVM HVC: done VM<n> (x1=0x…)`；其余进 `hypercall_dispatch`，**RAX = 状态码、RDI = 值字**（与 arm64 的
     x0 / x1 对称：值字回到 a1 的寄存器；补进 ADR-0034）。RIP：有 NRIPS 用 nRIP，否则 +3。
   - `CPUID`：执行 host 的 CPUID 后修饰：1.ECX 置 bit 31（hypervisor），清 VMX、MONITOR、x2APIC、XSAVE、OSXSAVE、AVX；
     8000_0001.ECX 清 SVM；8000_000A 全 0。RIP +2。
   - `MSR`（白名单）：EFER（读隐去 SVME；写只收 SCE / LME / NXE，LMA 由硬件管，SVME 恒置）、PAT（↔ G_PAT）；MSRPM 只放行
     VMLOAD / VMSAVE 管的那些：FS / GS / KernelGsBase、STAR..SFMASK、SYSENTER_CS/ESP/EIP；其余注入 #GP。RIP +2（注入 #GP 时不前进）。
   - `HLT`：RIP +1；本核队列有别人就让出（`VCPU_EV_YIELD` + `sched_yield_cur`），否则 `VCPU_EV_BLOCK` +
     `vcpu_arch_block`。
   - `INTR`：`STI; NOP; CLI` 收下挂起的物理中断后返回。
   - `SHUTDOWN`、`NPF`、`IOIO`、`VMEXIT_INVALID` 及其他：打印退出码、EXITINFO1/2、RIP，`VCPU_EV_OFF` 停这个 vCPU，
     pCPU 继续调度（同 arm64 的 `park_current_vcpu`）。
   - 计数进 `v->stats.exits`：HLT → WFX，VMMCALL → HVC，NPF → DABT，其余 OTHER。
9. **中断处理补全**（`common/lapic.c`，对齐 arm64 `irq_handler.c`）：定时器到期且不在 idle 窗口 →
   `sched_preempt_request()`；kick 且不在 idle 窗口、本核有待确认的 pause → `sched_preempt_request()`。
10. **测试 guest**（`tests/x86/guest/basic.S`，纯汇编，链接到 GPA 0x1000000）：32 位入口自建恒等页表与 GDT、
    经 EFER 的 WRMSR 进长模式；然后：CPUID 的 hypervisor 位与隐藏的 SVM 位；`HC_VERSION`；用 RDTSC 得到本 VM 独有的
    值写 FS / GS / KernelGsBase 与 XMM0；一次 HLT（让出）；三轮“空转约 0.1 s → 检查四个值 → `HC_GUEST_DONE(失败位 << 8 | 轮次)`”；
    最后死循环，不再退出。
11. **场景**：板子 `qemu_pc` 的 guest 区改到 GPA / HPA 0x1000000（VM1 的 HPA 0x40200000），`HV_GUEST=svm_xvm2`
    （两个 VM 的 vCPU0 都在 pCPU0）。`run_x86_test.sh` 支持 `X86_GUEST_LOADERS`（QEMU `-device loader`）装 guest。
    `make test-x86` 一次运行同时查 `boot.txt` 与 `tests/x86/expect/svm.txt`（关卡①修订 2）。

### 模块关系

```mermaid
flowchart LR
    SCHED["common/sched/sched.c<br/>sched_loop"] -->|vcpu_arch_*| SVM["arch/x86/svm/svm.c<br/>VMCB、NPT、退出分发"]
    SVM --> RUN["svm/svm_run.S<br/>CLGI/VMLOAD/VMRUN/VMSAVE"]
    SVM -->|hypercall_dispatch| HC["common/hypercall"]
    CPU["common/cpu.c / smp.c"] -->|x86_virt_cpu_init| SVM
    LAPIC["common/lapic.c<br/>x86_irq"] -->|sched_preempt_request| SCHED
    STUB["stub/hooks.c<br/>其余钩子"]
```

## 关卡①修订（2026-12-02，approve with changes，2 major / 7 minor / 2 nit；以本节为准）

1. （major）guest 的 EFER.SVME 是真的 1（VMRUN 要求），CPUID 隐藏不等于禁止：VMSAVE / VMLOAD 拿 host 物理地址读写，
   CLGI 会挡住抢占时钟，INVD 丢弃别的 VM 的脏行，XSETBV 改 VMRUN 不切换的 XCR0。拦截改为：INTR、NMI、CPUID、**INVD**、HLT、
   INVLPGA、IOIO、MSR、SHUTDOWN，VMRUN、VMMCALL、**VMLOAD、VMSAVE、STGI、CLGI、SKINIT、MONITOR、MWAIT、XSETBV**；
   除 VMMCALL 外这些 SVM / 缓存 / XCR0 指令一律注入 #UD。
2. （major）默认 `make test-x86` 的启动场景会真跑 Linux 占位布局的 VM（VM1 的 NPT 指向 2 GB 以外、PCI 洞里的 HPA）。
   改为**一次 QEMU 跑 svm_xvm2 镜像，同时对 `boot.txt` 与 `svm.txt` 检查**（runner 接受多个 expect 文件）；
   Linux 档只在 `test-x86-stub` 里链接。`vm_arch_create` 不核对 `ram_pa` 是否是 RAM，记 `ponytail:`。
3. （minor）初始状态取值（代码与此一致）：CS 0x10 / 属性 0x0C9B，数据段 0x18 / 0x0C93，界限 0xFFFFFFFF，CPL 0；
   TR 属性 0x008B 界限 0x67，LDTR 0x0082；CR0 0x31，EFER = SVME；DR6 0xFFFF0FF0，DR7 0x400，RFLAGS 2；G_PAT 0x0007040600070406。
4. （minor）EFER 写：保留位与 CR0.PG = 1 时改 LME 都注入 #GP；LMA 取 VMCB 的。PAT 写：含保留类型（2、3、> 7）注入 #GP。
5. （minor）EXITINTINFO 有效时原样写回 EVENTINJ，退出时正在投递的事件不丢。
6. （minor）CPUID 再隐去：leaf 7 的 AVX2 / AVX-512，leaf 0xD 全 0，0x4000_0000–0x4000_00FF 全 0（不透传宿主的 hypervisor 签名）。
   leaf 1 的 EBX 与 leaf 0xB 仍是宿主的 APIC ID / 拓扑，`ponytail:` 留给 HV-054。
7. （minor）HLT 的 block 分支本票没有测试；唤醒验收与“BLOCK 后再查一次”（arm64 gate-2 Important-2 的竞态）已写进 HV-042/AMD（H-257）。
8. （minor）失败位在 R12 里跨轮累积（不清零），任何一轮的失败都留到第 3 轮的载荷里。变异写准：
   只去掉 **guest 的** VMLOAD / VMSAVE（保留 host 的 VMLOAD）→ FS / GS / KernelGsBase 检查失败（载荷 0x70xx）；
   去掉 VMRUN 前的 STI → 没有 INTR 退出，VM1 跑不到；另加：定时器不请求抢占、put 不 FXSAVE。
9. （minor）钩子契约表 AMD 列标注实现位置；风险等级 R3；TCG 测不到 ASID 标记与 `TLB_CONTROL`（QEMU 在 VMRUN / #VMEXIT
   换 CR3 时整体刷 TLB），真机前记为缺口。
10. （nit）`ponytail:`：RIP 按固定长度前进，假设没有前缀（HV-053 的解码器之前）；host 保存页只在初始化时 VMSAVE 一次，
    以后改 host 的 GS 基址、TR、STAR 要重做。ASID = `vmid` 须在 [1, ASID 数) 内；`TLB_CONTROL` 用过一次即清 0。
    被拦截的 NMI 在 STGI 时投给 host 的向量 2，`x86_exception` 当作 EXCEPTION 停机。
11. （nit）GoF 用词：后端选择是“编译期替换（ADR-0032）”，不是 Bridge；kick → `sched_preempt_request` 在 x86 上冗余
    （每次退出都过安全点），为与 arm64 对齐保留。

## 关卡②（2026-12-02，R3，approve with changes，3 major / 5 minor / 若干 nit；全部处理或记为决定）

1. （major）VMMCALL 在任何 CPL 都能执行：guest 的用户态能以 Service VM 身份调 hypercall。`do_vmmcall` 在 CPL ≠ 0 时
   回 `HC_EPERM`（补进 ADR-0034）；guest 最后降到 ring 3 调 `HC_GUEST_DONE(0xBAD)`，expect 文件禁止它出现。
2. （major）隔离拦截与注入路径没有测试。guest 加了最小 IDT（#DB、#UD、#GP）与探针：VMLOAD、VMSAVE、CLGI、STGI 须 #UD
   （失败位 0x200），INVD 须 #UD（0x400），未知 MSR、EFER.SVME、分页开着时清 LME、PAT 类型 2 须 #GP（0x800），单步须收到 #DB（0x1000）。
   QEMU 改用 `-cpu qemu64,+svm,+npt,-hypervisor,+xsave`，hypervisor 位与 XSAVE 隐藏才可观测。IOIO 与 XSETBV 测不到，记入已知限制。
3. （major）#DB / #AC 不拦截时，guest 能让 CPU 在投递里死循环、不产生 INTR 退出（CVE-2015-8104 / 5307），抢占失效。
   改为拦截二者并原样重新注入（同 KVM）。
4. （minor）HLT 让出没有观测点 → 验收如实改写（见上）。
5. （minor）`svm_run` 的寄存器只部分覆盖 → guest 用 RDTSC 派生值填 RBX、RBP、RSI、R8–R11、R15，每轮的空转与 VMMCALL 后核对（0x100）。
6. （minor）hypervisor 位检查在 qemu64 上不证明什么 → 见 2 的 CPU 型号。
7. （minor）EXITINTINFO 原样写回对软件事件（INTn、#BP、#OF）不对 → 只写回外部中断、NMI 与其他硬件异常，软件事件靠 RIP 重新执行。
8. （minor）过时文字：钩子契约表（实现范围、AMD 列说明、INTR 一行）、`architecture-x86.md`、Makefile 注释、本 spec §8 的放行 MSR 列表。
   `CLAUDE.md` 与 `REVIEW.md` 是规则文档，提给用户。
9. （nit）`svm_run.S` 补 `.note.GNU-stack`，`svm_run` 返回 `void`；NMI 注释写明 host 会停机；VMSAVE / STGI / CLGI 用具名常量；
   arch Makefile 文件头去重；ASID 唯一性记 `ponytail:`；RDTSC 值截到 47 位保持规范地址；PKRU 进“不切换”列表；
   runner 的 EXCEPTION 检查只报一次。`[hv] BUG: vuart … not claimable` 行仍在（XL-018 起已知，HV-054 定 x86 VM 布局后消失）。

## 设计模式检查（GoF）

- 后端选择：编译期替换（`X86=svm|vmx` 选目录，`x86_virt_cpu_init` 是唯一的跨目录入口；ADR-0032），不建运行期 ops 表
  （ADR-0032 已否决）。
- 退出分发：一个 `switch (exitcode)`。ACRN 的 `vm_exit_dispatch_table` 是表驱动的 **Command**，九种退出用表是多余的
  间接层；退出种类超过二十种（HV-053 加 IOIO / NPF 解码后）再改表。
- 放弃：给 VMCB 做访问器类。偏移宏 + 一个 `vmcb.h` 足够。

## 已知限制

- 静态 NPT：每 VM 一段 2 MB 对齐的 RAM，同一个 1 GB 内；不拆除、不回收 ASID（HV-045/AMD）。
- 没有虚拟中断：HLT block 后没有唤醒源（HV-042/AMD）；guest 的 LAPIC / IOAPIC 访问得到 NPF 而停 vCPU。
- VMCB clean 位恒 0、`TLB_CONTROL` 只在 load 时置 1（TCG 没有 clean / FlushByAsid；真机按 CPUID 再细化）。
- MSR 白名单只有 EFER、PAT；Linux 需要的其余 MSR 在 HV-054 补。
- VMRUN 不切换的状态没有切换：DR0–DR3、TSC_AUX、PKRU、XCR0（XSETBV 已拦截，所以 XCR0 不会变）。guest 用到调试寄存器前要补。
- guest 的 CR4 写不拦截：guest 自己置 CR4.OSXSAVE 后，QEMU 上下一次 VMRUN 得到 VMEXIT_INVALID，只停这个 vCPU（实测）。
  CPUID 已隐去 XSAVE，守规矩的 guest 不会这么做；XSETBV 拦截因此没有场景测试。
- 以下拦截按设计对 guest 透明、场景测不到，靠代码审查：IOIO（guest 碰端口就停 vCPU；HV-053 的 PIO 仿真场景顺带验证 IOPM）、
  #DB / #AC 拦截（场景只验 #DB 重新注入后仍送达）、EXITINTINFO 写回（TCG 上从未出现有效值）。
- `-mgeneral-regs-only` 是 FPU 不在退出时切换的前提；放开它要先给 host 加 FPU 保存。

## 验收

- `make test-x86`（一次 QEMU，`boot.txt` + `svm.txt`）：两个 VM 都打印到 `done VM0 (x1=0x3)` 与 `done VM1 (x1=0x3)`（失败位为 0、三轮都到）；
  guest 只有在被抢占时另一个才能跑到第 3 轮（每个 guest 最后死循环不退出）。
- 变异（关卡①修订 8、关卡②）：只去掉 guest 的 VMLOAD / VMSAVE、去掉 VMRUN 前的 STI、定时器不请求抢占、put 不 FXSAVE、
  `INTERCEPT4` 只留 VMRUN / VMMCALL、去掉 CPL 检查、不置 hypervisor 位、去掉 PAT 检查、#DB 不重新注入、`svm_run` 换 r9 / r10 的
  保存槽，各自都让场景失败。
- HLT 让出没有单独的观测点：去掉让出时，时间片抢占仍能让场景通过。本票只保证 HLT 不停机、不丢状态，让出的可观测验收归 HV-042/AMD。
- `make test-x86-stub`、`make test`（ARM）、`make host-test`、`check-arch-boundary` 不变绿。
