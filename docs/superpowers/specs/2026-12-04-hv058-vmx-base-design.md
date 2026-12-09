# HV-058：VMX vCPU 运行基座（VMXON、VMCS、VMLAUNCH 循环、退出分发、寄存器缓存）与嵌套 KVM gate

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。约 45 分钟完成，在时间盒内。
**Linear**：H-276（HV-058）。
**时间盒**：8 小时（2026-12-04 06:58 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：Intel（新目录 `hypervisor/arch/x86/vmx/`）。AMD 行为不变（`X86=svm` 仍是默认，链接的对象相同）；arm64 不改。
**ABI**：不变。测试 guest 在 `X86=vmx` 下用 VMCALL（`-Dvmmcall=vmcall`），hypercall 约定本来就写的是 “VMMCALL / VMCALL”。
**风险**：R3（上下文切换：guest 寄存器、MSR、CR2 在 VM 之间的隔离；二级地址翻译）。

## 目标

`X86=vmx` 能构建，并在嵌套 KVM 上通过不依赖 SVM 的 `make test-x86` 场景：basic（含 hypercall）、PIO（uart）、MMIO 解码（mmio）。
主要移植 ACRN 的 `arch/x86/vmx.c`、`guest/vmcs.c`、`guest/vmexit.c`、`guest/vmx_asm.S`、`guest/vcpu.c`。

不在范围：EPT 编辑（H-278）、VM 销毁与复位（H-277）、中断注入（H-279）、Linux guest（H-280）。
跑测试 guest 所需的最小 EPT（建 VM 时静态映射）在范围内，标 `shortcut:`。

验收：`make test-x86 X86=vmx` 三次连续全绿；`make test-x86`（svm，9 PASS）与 `make test` 不回退；host-test 覆盖退出解码与寄存器缓存写回规则。

## 第一步：嵌套 KVM 给 L1 的 VMX 能力（本机实测）

主机 i5-13400（Raptor Lake），`kvm_intel nested=Y`，QEMU 9.2.4 `-accel kvm -cpu host,-hypervisor`。`x86_virt_cpu_init` 在 pCPU0 上把
能力 MSR 原样打印（`x86: VMX caps: ...` 三行），再打印解码结果。本机 gate 日志里的结果：

```
x86: VMX caps: basic 0xd8100011e57ed0 pin 0xff00000016 proc 0xfff9fffe04006172 proc2 0x6137bff00000000 exit 0x7fffff00036dfb entry 0xf3ff000011fb
x86: VMX caps: ept/vpid 0xf0106334041 misc 0x20000165 cr0 0x80000021/0xffffffff cr4 0x2000/0x772fff
x86: VMX caps: EPT 1 (4-level 1, WB 1, 2M 1, INVEPT 1), VPID 1, unrestricted guest 1, secondary 1, TPR shadow 1
x86: VMX caps: APIC-access 1, x2APIC-virt 1, APIC-register-virt 1, virtual-interrupt delivery 1, posted interrupts 1, preemption timer 1, VMCS shadowing 1, TSC-deadline 1
```

| 能力 | 嵌套 KVM 给 L1 | 本票用不用 |
|---|---|---|
| EPT（4 级、WB、2 MB 页、INVEPT 单上下文） | 有 | 用（2 MB 叶子、INVEPT 单上下文） |
| VPID | 有 | 不用（已知缺口，只影响性能） |
| unrestricted guest | 有 | 用（guest 从平坦保护模式、分页关着起步） |
| secondary 控制、TRUE_ 控制 MSR（basic bit 55） | 有 | 用 |
| TPR shadow、APIC-access、x2APIC 虚拟化、APIC 寄存器虚拟化、虚拟中断投递、posted interrupt | 都有 | 不用（H-279 用） |
| VMX preemption timer | 有 | 不用 |
| VMCS shadowing（L1 自己的 L2 不需要；它决定 L1 的 VMREAD 是否陷入 L0） | 有 | — |
| TSC-deadline（CPUID.1:ECX[24]） | 有 | vLAPIC 已模拟 |
| CR0 fixed0 / fixed1 | 0x80000021 / 0xffffffff | NE 归 host |
| CR4 fixed0 / fixed1 | 0x2000 / 0x772fff | VMXE 及 fixed1 之外的位归 host |

basic 的 VMCS 版本号 0x11e57ed0 是 KVM 的 vmcs12 版本，内存类型 WB（basic 位 53:50 = 6）。

## 现状（读代码核实）

- `common/vendor.h` 是厂商接缝（XL-021）：后端提供访问函数与 `vcpu_arch_*` / `vm_arch_*` 钩子，`common/vmexit.c` 处理退出的语义。
- 访问函数也会在别的 pCPU 上被调用：`vcpu_arch_io_complete`（Service VM 的 pCPU，目标是 **从不 put 的** BLOCKED_IO vCPU，
  MMIO 完成会读写 RIP、读 RFLAGS）、SIPI（发送方）、IPI / 定时器唤醒读 RFLAGS。VMREAD 只能读本 pCPU 的当前 VMCS。
- 调度器：`launched == false` 走 `vcpu_arch_load`，每次 `vcpu_arch_reset` 之后都会这样（`vm_lifecycle.c`、`start_ap`）；
  否则 `vcpu_arch_resume`。切走时 `vcpu_arch_put`，HLT 阻塞时 `vcpu_arch_block`。
- `svm/npt.c` 的表项：P(0) RW(1) U(2) PS(7)，地址位与 EPT 相同；读成 EPT 就是 R / W / X、PS，内存类型位 5:3 为 0（UC）。
- `make test-x86` 的场景、expect 文件和 guest 都按 SVM 写（VMMCALL、`SVM NPF ... info=` 的 EXITINFO 格式）。
- `check-arch-boundary` 的 x86-vendor 规则已经拦 `vmx/` 头文件和 `VMCS_*`。

## 决定

### D1 寄存器缓存：每次退出全读，setter 记脏，进入前写回

`vmx/vmx_regs.c`：`struct vmx_regs` 存 RIP、RSP、RFLAGS、CR0/3/4、EFER、PAT、CS base / AR、SS AR、可中断状态、
VM-entry 中断信息与错误码，共 14 个字段；`dirty` 位图对应 ACRN 的 `reg_updated`。
- 退出后 `vmx_regs_load` 读全部非脏字段；进入前 `vmx_regs_flush` 写脏字段并清零位图；
- 新 VMCS（`vcpu_arch_load`）把位图置满，14 个全写。

与 ACRN 的差别：ACRN 按需读（`reg_cached`）。这里的读者可能在别的 pCPU 上，也可能面对一个没 put 的 BLOCKED_IO vCPU，
它无法知道本 pCPU 是否持有这个 VMCS，所以每次退出都读全。代价是每次退出 14 次 VMREAD；嵌套 KVM 用 VMCS shadowing 时这些不陷入。
票面要求的“RFLAGS 在 put / block 时写回内存”因此自然满足（任何时候内存里的都是最近一次退出的值），`put` / `block` 只剩 FXSAVE。

RAX 在 VMX 下就在 GPR 帧（`struct arch_regs`）里，不进缓存；RSP 进缓存（VMCS 的 `GUEST_RSP`）。

### D2 VMCS 在 vCPU 绑定的 pCPU 上、由 `vcpu_arch_load` 建

`vcpu_arch_reset`（任何 pCPU）只写内存：`vmx_regs` 的初值（32 位平坦保护模式，与 svm.c 相同）、CR0/CR4 影子、MSR 交换表。
`x86_guest_sipi` 也只写内存（实模式标记、向量、CS base / AR、RIP、CR0 影子）。`vcpu_arch_load` 在目标 pCPU 上
VMCLEAR → VMPTRLD → 写 host 状态、控制位、段寄存器（平坦或实模式），并 INVEPT 这个 VM 的 EPTP（根页可能是复用的，对应 SVM 的
`TLB_CONTROL = 1`）。`vcpu_arch_resume` 只在本 pCPU 当前 VMCS 不同时 VMPTRLD。

### D3 控制位与 guest 隔离

- pin：外部中断退出、NMI 退出（NMI 退出后在 host 上 `int $2`，和 SVM 一样由 `x86_exception` 报告并停机）。
- primary：HLT、MWAIT / MONITOR、CR8 读写（没有 TPR shadow 时 guest 会直接改 host 的 TPR）、无条件 I/O 退出、MSR 位图、secondary。
  有 TRUE_ 控制 MSR 时 CR3 load / store 与 INVLPG 不退出。
- secondary：EPT、unrestricted guest（必需），RDTSCP、INVPCID（可用就开，与 SVM 原生执行一致）。
- exit：64 位 host、存取 PAT、存取 EFER，不在退出时应答中断（与 SVM 一样，退出后 `sti; nop; cli` 取走）。
- entry：载入 PAT、EFER；IA-32e 模式位由 CPU 在每次退出时按 EFER.LMA 存回（SDM 与 KVM 嵌套实现一致），后端只在建 VMCS 时写 0。
- 异常位图：#DB、#AC（CVE-2015-8104 / 5307，和 svm.c 相同）。
- MSR：全部退出，除了 FS / GS base、SYSENTER_CS/ESP/EIP（VMCS guest 字段自动切换）和 STAR、LSTAR、CSTAR、SFMASK、KERNEL_GS_BASE
  （VMX 不切换；每个 vCPU 一张 5 项表，同一张表既做 VM-exit MSR-store 又做 VM-entry MSR-load；host 不用 SYSCALL / SWAPGS）。
  对应 SVM 用 VMLOAD / VMSAVE 切换的同一组 MSR。
- CR2：VMX 不切换，`vcpu_arch_run` 在进入前写、退出后读。
- CR0 / CR4：VMX 固定的位（CR0.NE、CR4.VMXE 以及 fixed1 之外的位）归 host，guest 通过影子看到自己的值；unrestricted guest 放开 PE / PG。

### D4 EPT：复用 `svm/npt.c`（shortcut）

`vm_arch_create` / `destroy` / `gpa2hpa` 是 svm.c 的同构版本，表由 `svm/npt.c` 建：它的表项读成 EPT 是 RWX、内存类型 UC。
嵌套 KVM 自己决定 L2 内存的类型（`vmx_get_mt_mask` 不看 L1 的 EPT 类型位），所以 gate 不受影响；真机上 guest RAM 会是 UC。
H-278（EPT 编辑）合并两个 walker 时给 EPT 自己的叶子格式（WB、按 `VM_MEM_X` 给 X）。`vm_arch_mem_region` 暂时返回 `VM_MEM_EINVAL`。
EPTP = 根 | 4 级 | WB。

### D5 退出分发

`VMCS_EXIT_REASON` 低 16 位分发，bit 31（进入失败）停 vCPU。IDT-vectoring 信息里的外部中断、NMI、硬件异常在下次进入时重投
（svm.c 的 EXITINTINFO 规则；VMX 把 INTn、#BP、#OF 归为软件类型，天然不在其中）。

| 退出 | 处理 |
|---|---|
| 外部中断 | `sti; nop; cli` |
| 异常 / NMI | NMI → `int $2`；#DB、#AC 重新注入；其他停 vCPU |
| CPUID、RDMSR / WRMSR、VMCALL、HLT | `x86_exit_cpuid` / `x86_exit_msr` / `x86_exit_hypercall` / `x86_exit_hlt` |
| VMX 指令、INVEPT、INVVPID、VMFUNC、INVD、MONITOR、MWAIT、XSETBV | 注入 #UD（不提供嵌套） |
| I/O | `vmx_io_decode`：串操作、REP 拒绝并停 vCPU；否则跳过指令后 `x86_exit_pio` |
| EPT violation | `vmx_ept_mmio`（读或写、无表项、最终翻译、不在投递事件）且 `x86_mmio_claims` → `x86_exit_mmio`；否则打印并停 vCPU |
| 其他（三重错误、MOV CR、进入失败……） | 打印退出码与 qualification，停 vCPU |

`x86_guest_skip` 用 `VMCS_EXIT_INSTR_LEN`，忽略调用方的长度（ACRN 的做法）。

### D6 gate

`make test-x86 X86=vmx`：同一个 `svm_x86` profile 用 VMX 后端构建到 `build/test-x86-vmx`，guest 用 `-Dvmmcall=vmcall` 构建，
`run_x86_test.sh` 新增 `X86_TEST_ACCEL` / `X86_TEST_CPU`（`kvm`、`host,-hypervisor`）。本机登录会话缺 kvm 组，要
`sg kvm -c 'make test-x86 X86=vmx'`，并照例 flock。三个场景：

| 场景 | expect | 跑 / 不跑 |
|---|---|---|
| basic | `boot.txt` + `vmx.txt` | 跑 |
| uart | `vmx-uart.txt` | 跑 |
| mmio | `vmx-mmio.txt` | 跑 |
| lifecycle | — | 不跑：VM 销毁重建（H-277，VMCLEAR 未做） |
| npt | — | 不跑：EPT 编辑（H-278） |
| irq | — | 不跑：中断注入（H-279） |
| pt / pt-absent | — | 不跑：AMD-Vi 场景；VT-d 没有移植 |

VMX 的三个 expect 文件和 SVM 的一一对应，只是后端相关的行（`VMX on: EPT`、`VMX EPT: ... qual=`）不同。

### D7 边界检查

x86-vendor 规则原本就拦 `vmx/` 的头文件与 `VMCS_*`；本票把 VMX 新增的标识也加进去：`VMX_*`（寄存器缓存枚举、退出码）和
`vmcs_read` / `vmcs_write`。

### D8 设计模式（GoF）检查

- 复用：**Template Method** 式的 vendor 接缝（XL-021）——common 的 `x86_exit_*` 是固定流程，后端只填解码与访问函数；
  VMX 完全按 svm.c 的形状实现同一组钩子，不新增接口。
- 采用：寄存器缓存是 **Proxy**（写回代理）：访问函数面对内存副本，`flush` / `load` 在进入、退出两点与 VMCS 同步，
  `vmx_regs_load` / `flush` 以函数指针接收 VMREAD / VMWRITE，host-test 用假的 VMCS 替换。
- 放弃：运行期 **Strategy** / ops 表选后端（ADR-0032 规定编译期选择）；二级页表的 **Bridge**（NPT / EPT 两种表项格式各一个
  ops 表，ACRN `pgtable.c`）——本票的 EPT 只是静态映射，格式差异只有内存类型，留给 H-278 合并 walker 时决定。

## 与参照的差异

- ACRN：`reg_cached` 懒读 → 这里每次退出全读（D1）；ACRN 拦 CR0 / CR4 写入并模拟（`vcpu_set_cr0`）→ 这里只拦 VMX 固定的位，
  拦到就停 vCPU（H-280）；ACRN 的 VM-exit 应答中断（`ACK_IRQ`）并自己分发 → 这里不应答，沿用 SVM 的 `sti; nop; cli`；
  ACRN 有 IBRS / RSB 填充 → 未做（SVM 后端也没有）；ACRN 每个 pCPU 一个真 TSS → 这里 host TR 用一个没有 GDT 描述符的选择子（shortcut）。
- KVM：VPID、TPR shadow、APICv、MSR 自动切换按需——都未启用；KVM 的 #UD 拦截把 VMMCALL 改写成 VMCALL → 这里让 guest 直接用 VMCALL。
- Xen：`vmx_vmenter_helper` 同样在进入前写回 guest RIP/RSP/RFLAGS 外的状态由 `vmx_vmcs_enter` 保证当前 VMCS；Xen 在跨 pCPU 访问时
  `vmx_vmcs_enter` 临时加载别人的 VMCS（要 IPI 对方 VMCLEAR），这里用内存副本避免跨 pCPU 的 VMCS 迁移。

## 时序

```mermaid
sequenceDiagram
    participant S as sched_loop（vCPU 绑定的 pCPU）
    participant B as vmx.c
    participant R as vmx_regs
    participant A as vmx_run.S
    participant C as common/vmexit.c
    participant O as 其他 pCPU（io_complete / SIPI）
    O->>B: vcpu_arch_reset / x86_guest_sipi（只写内存）
    S->>B: vcpu_arch_load（launched == false）
    B->>B: VMCLEAR、VMPTRLD、host 状态、控制位、段、INVEPT
    B->>R: dirty = 全部
    loop 每次进入
        S->>B: vcpu_arch_run
        B->>R: vmx_regs_flush（VMWRITE 脏字段）
        B->>A: vmx_run(regs, launched)
        A-->>B: VM exit（GPR 存回 regs）
        B->>R: vmx_regs_load（VMREAD 14 个字段）
        B->>B: 读退出原因 / qualification，重投 IDT-vectoring 事件
        B->>C: x86_exit_*（经访问函数读写 vmx_regs）
    end
    O->>R: vcpu_arch_io_complete：set_rip / rax（内存，记脏）
```

```mermaid
classDiagram
    direction LR
    class vendor_h["common/vendor.h"]
    class vmx_c["vmx/vmx.c"] {
        x86_virt_cpu_init：VMXON、能力日志
        vm_arch_create / destroy / gpa2hpa（EPT）
        vcpu_arch_reset / load / resume / put / block / run
        x86_guest_* 访问函数
        VT-d 缺省钩子
    }
    class vmx_regs_c["vmx/vmx_regs.c"] {
        struct vmx_regs：val[14]、dirty
        vmx_regs_load / vmx_regs_flush
        vmx_io_decode / vmx_ept_mmio / vmx_reinject
    }
    class vmx_run_S["vmx/vmx_run.S"] {
        vmx_run：VMLAUNCH / VMRESUME
        vmx_exit：HOST_RIP
    }
    class npt_c["svm/npt.c（shortcut：兼作 EPT）"]
    class vmexit_c["common/vmexit.c"]
    vmx_c ..|> vendor_h : 实现后端一半
    vmx_c --> vmx_regs_c
    vmx_c --> vmx_run_S
    vmx_c --> npt_c
    vmx_c --> vmexit_c : 解码后调用 x86_exit_*
    vmexit_c ..> vendor_h
```

## 测试

- host-test `x86_vmx_test`（假 VMCS）：退出全读；无写不回写；setter 下次进入写一次；脏字段在 load 时保留；新 VMCS 写全部 14 个；
  CR 固定位；I/O qualification（OUT / IN 各宽度、串、REP、非法宽度）；EPT violation 分类（最终翻译 / 页表遍历 / 无线性地址 /
  取指 / 已映射 / 投递事件中）；重投类型（外部中断、NMI、带错误码的 #PF 重投，INTn、INT3、无效不重投）。
- QEMU：`make test-x86 X86=vmx` 三个场景三次；`make test-x86`（svm）9 PASS、`make test` 等全量 gate 不回退。

## 结果

全部在本分支（base develop 3466197）上跑，QEMU 都在 flock 下，日志在 `hv-artifacts/h276/logs/`。

| gate | rc | 证据 |
|---|---|---|
| `make host-test` | 0 | 76 个 PASS 行，含 `x86_vmx PASS (46 assertions)` |
| `make` / `make dm` / `make -s dm-x86` | 0 / 0 / 0 | |
| `make test` | 0 | `ALL PASS`；唯一的 `service reported quiescence FAIL` 是预期的反例 |
| `make test-linux` | 0 | `Linux XVM PASS` |
| `make test-x86`（svm） | 0 | 9 个 PASS（boot、svm、lifecycle、npt、uart、mmio、irq、pt、pt-absent） |
| `make test-x86-linux` | 0 | `x86 Linux PASS` |
| `make test-x86-dm` | 0 | `x86 DM PASS` |
| `sg kvm -c 'make test-x86 X86=vmx'` ×3 连续 | 0 / 0 / 0 | 每次 4 个 PASS：boot、vmx、vmx-uart、vmx-mmio |

VMX 场景的关键行：basic 两个 VM 三轮都是 `x1=0x1/0x2/0x3`（失败位为 0：寄存器、FS/GS/KernelGsBase、XMM0 跨切换保持，
SVM 指令与 INVD #UD，坏 MSR #GP，#DB 单步送达），ring 3 的 hypercall 被拒；uart 的串操作被拒
`[hv] VMX IOIO: VM1 port 0x3f8 info=0x3f80010`；mmio 的页表遍历落在设备页 `[hv] VMX EPT: VM1 gpa=0x3f000000 qual=0x81`
（bit 7 有、bit 8 无：guest 页表遍历，不是 MMIO）。

变异（各做一次，确认失败后还原，`cmp` / `git diff` 干净）：

| 变异 | 结果 |
|---|---|
| `vmx_regs_load` 覆盖脏字段 | `x86_vmx` FAIL |
| `vmx_regs_flush` 不清脏位 | FAIL |
| `vmx_ept_mmio` 不看 bit 8（页表遍历当 MMIO） | FAIL |
| `vmx_io_decode` 放过 REP（只拦 bit 4） | 第一次 PASS：测试只有 bit 4+5 同时置位的用例；补 REP 单独置位的用例后 FAIL |
| `vmx_reinject` 重投 INTn（类型 4） | FAIL |
| VM-entry MSR-load 计数改 0（KERNEL_GS_BASE 等不再切换） | QEMU basic：VM0 `x1=0x4001`（0x40：KernelGsBase 被 VM1 改了），`vmx.txt` FAIL |
| x86-vendor 规则：common 里出现 `VMX_RIP`、`vmcs_read`、`#include "../vmx/vmx_regs.h"`、`VMCS_GUEST_RIP` | 四个都 rc=1 |

## 已知缺口

- VM 销毁 / 复位不 VMCLEAR（H-277）：vCPU 换 pCPU 前，原 pCPU 上仍是当前的 VMCS 必须先在那里 VMCLEAR；`cur_vmcs[]` 也要清。
  `vcpu_arch_destroy` 不碰 VMCS 页（活动 VMCS 的内存不能用普通写改）。
- EPT 编辑（H-278）：`vm_arch_mem_region` 返回 EINVAL；改表后要对每个 vCPU 的 pCPU INVEPT；EPT 叶子是 UC（D4）。
- 中断注入（H-279）：没有 `vlapic_flush`、中断窗口退出、TPR shadow；CR8 读写现在退出并停 vCPU。
- Linux（H-280）：MOV CR 退出（CR0.NE、CR4.VMXE 影子不同、CR8）停 vCPU；SIPI 的实模式进入写好了但没有 gate 跑过；
  没有 VPID（每次 VM 切换刷新 guest 的线性映射，只影响性能）。
- 没有 VT-d：`x86_iommu_init` 打印不支持，有直通表的 VM 不启动。
- host TR 没有真 TSS（shortcut，见 vmx.c）。
- 只在嵌套 KVM 上验证，真机 VMX 未验证。
