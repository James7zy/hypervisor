# XL-021：x86 厂商接缝，svm.c 中的厂商中立逻辑下沉到 arch/x86/common

**状态**：完成；独立评审的发现已处理，全部门禁通过。
**Linear**：H-270。**时间盒**：两天（排期决定写在票里）；实际用时不到一天。
**依据**：ADR-0032：编译期用 `X86=svm|vmx` 选一个后端，`arch/x86/common` 放厂商中立层，不设运行期 ops 表。

## 背景

AMD-Core 和 AMD-DM 期间只有一个后端，所以 CPUID / MSR 策略、hypercall 分派、HLT、MMIO 与端口模拟、vLAPIC / vIOAPIC 的投递、SIPI、复位与睡眠端口都写在 `svm/svm.c` 里，约 1290 行。用户评审 DM-012/AMD 时指出：x86 只实现了 AMD，没有给 Intel 留位置。DM-012/AMD 的 `io_fwd.c` 是按新做法写的第一个样板。

## 结果

| 文件 | 行数 | 内容 |
|---|---|---|
| `svm/svm.c` | 1292 → 604 | VMCB、NPT、ASID、VMRUN；EXITCODE / EXITINFO 解码；EVENTINJ、V_IRQ 中断窗口、V_TPR；`vendor.h` 后端一半的访问函数 |
| `common/vendor.h`（新） | — | 接缝：后端提供的访问函数，以及后端调用的 common 入口 |
| `common/vmexit.c`（新） | 418 | CPUID、MSR、hypercall、HLT、端口 I/O、MMIO 的解码与完成、`vcpu_arch_io_complete` |
| `common/vintr.c`（新） | 316 | vLAPIC / vIOAPIC 实例与锁、LAPIC timer、IPI、SIPI、virq 钩子、vCPU 复位与销毁的中立部分 |
| `common/vintr.h`（新） | — | `vintr.c` 给 `vmexit.c` 和 `vm_x86.c` 用的内部接口 |
| `common/vm_x86.c`（新） | 104 | 静态 Linux VM 的启动布局、0xCF9 复位端口、S5 睡眠端口、`vm_arch_devices_init` |
| `common/x86.h` | — | EFER 的架构位从 `vmcb.h` 移到这里；SVME 留在 `vmcb.h` |
| `arch/x86/Makefile` | — | 加入三个新对象；`X86=vmx` 仍报“未实现”，报错里写明后端要提供 `vendor.h` 里后端的那一半 |
| `scripts/check-arch-boundary.sh` | — | 新规则 `x86-vendor`：`arch/x86/common` 不 include `svm/`、`vmx/`、`vmcb.h`、`vmcs.h`，代码里也不出现 `VMCB_*` / `VMCS_*`；`tests/check_arch_boundary_rule_test.sh` 加 4 个反例和一个只在注释里出现的正例 |
| `tests/host/x86_vmexit_test.c`（新） | — | 把 `vmexit.c` 链接到一个用普通变量实现的假后端，22 条断言 |

接缝表（每个后端符号的 AMD 实现，以及 Intel 移植时对照的 ACRN 文件）和 Mermaid 类图都在 [architecture-x86.md §8.1](../../reference/x86/architecture-x86.md)，这里不重复。

```mermaid
sequenceDiagram
    participant S as svm.c（后端）
    participant E as common/vmexit.c
    participant I as common/vintr.c
    participant V as vendor.h 访问函数（svm.c 实现）
    S->>S: VMRUN 返回，解码 EXITCODE / EXITINFO
    S->>E: x86_exit_msr(v, wr)
    E->>V: x86_guest_rax / x86_guest_ctl
    E->>I: x86_apic_result / x86_lapic_timer_sync（APIC MSR）
    E->>V: x86_guest_set_rax、x86_guest_skip(v, 2)，或 x86_guest_inject(#GP)
    S->>S: 下次进入前 irq_flush：x86_vlapic + vlapic_flush → EVENTINJ / V_IRQ
```

## 设计决定

- **接缝是一组普通函数，不是 ops 表。** 后端的符号在链接时解析，与 `vm_arch_*` / `vcpu_arch_*` 钩子是同一种做法。对 VMX 来说，函数调用的开销远小于一次 VMREAD。
- **访问函数取单个值；只有指令解码要的一组字段打包成 `struct x86_guest_ctl`。** 包里有 CR0/3/4、EFER、CS base、CS.L/D。`cpu_mode` 的推导因此留在 common，后端只负责把 CS 属性从自己的格式（VMCB 的压缩格式、VMCS 的访问权限）里拆出来。
- **guest 视角的 EFER 由后端给出。** SVM 要求 guest 的 EFER.SVME 必须为 1，读的时候要藏起来、写的时候要补上。VMX 的 LMA 则跟随 VM-entry 控制位。所以 common 只检查保留位和“分页开启时 LME 不能变”，存入交给 `x86_guest_set_efer`。
- **日志前缀由后端给出（`x86_virt_name`）。** gate 按 `[hv] SVM: VM2 reset …`、`SVM HVC: done …` 这类行匹配，搬移以后每一行的文字都不变。VMX 的日志会是 `VMX …`，到时 gate 按后端选择期望文本。
- **中断注入留在后端。** EVENTINJ 与 V_IRQ 窗口对应的是 VM-entry interruption info 和 interrupt-window exiting，两者的形状不同。common 的 `vlapic_flush` 给出“注入哪个向量、要不要开窗口”，后端只负责把结果写进自己的控制块。V_TPR 与 CR8 的同步也属于后端：VMX 用 TPR shadow。
- **二级页表的策略留在后端。** 拒绝把 RAM 映射到 APIC 页、Service VM 的 io_req 页映射、ASID 唯一性检查都与 `npt_map` 绑在一起；票里写明 svm.c 保留 NPT 和 ASID。VMX 写 EPT 时如果出现同样的约 30 行，再抽出一个二级页表接缝。这一点作为已知缺口记录。
- **访问函数可以对不在本 pCPU 上运行的 vCPU 调用**（`vcpu_arch_io_complete`、SIPI、IPI 唤醒）。SVM 的 VMCB 是普通内存，所以没有问题；VMX 要缓存这些字段，见“已知缺口”。
- **FXSAVE / FXRSTOR 放进 `vendor.h` 的 inline 函数。** 它与厂商无关，两个后端都在 load / put / block 时调用。

## 模式对照（GoF）

- **采用：模板方法的编译期形态。** `vcpu_arch_reset` / `destroy` 和 `vm_arch_create` 由后端实现，在固定的位置调用 common 的 `x86_vcpu_reset` / `x86_vcpu_destroy` / `x86_vm_boot_prepare`。
- **采用：适配器。** `vendor.h` 的访问函数把 VMCB（将来是 VMCS）适配成 common 需要的 guest 状态视图。
- **放弃：策略 / 抽象工厂。** 运行期的厂商 ops 表已被 ADR-0032 否决：一次构建只有一个后端，间接调用没有收益。
- **放弃：为每类 exit 设一个命令对象。** 两个后端的退出码完全不同，解码本来就在后端；common 只需要几个已经解码好的入口函数。

## 行为不变的依据

- 代码按原样搬移，注释随代码一起走。改写的只有以下几处：
  - `mmio_park` 打印的 GPA 原来读 EXITINFO2，现在读 `x86_exit_mmio` 记下的同一个值；
  - `irq_wakeable` 原来要判断“VMCB 不为空”，现在由 `x86_guest_rflags` 对未复位的 vCPU 返回 0，等价；
  - `x86_exit_msr` 对 EFER 的检查改用 guest 视角的 EFER（去掉了 SVME）。比较的是 LME 位，结果相同。
  - 取指传给 `x86_paging` 的 EFER 同样去掉了 SVME；`guest_fetch.c` 只看 LMA，结果相同。
  - CS.D 改为在取指之前读出，原来在之后读；两次读之间 VMCB 不会变。
  - MSR 的读写方向（EXITINFO1 bit 0）改由后端解码，作为参数传入。
- 门禁：见下一节。`make test-x86` 的 7 个场景、两个 Linux gate 和 DM 出口 gate 匹配的日志行一字不变。

## 已知缺口

- **调用约定（评审 1）**：访问函数会对不在本 pCPU 上运行的 vCPU 调用，`vendor.h` 与 §8.1 已写明。VMX 后端要把这些字段缓存在内存里，ACRN 的做法是 `run_context` 加 `reg_cached` / `reg_updated`。SVM 不受影响。
- vCPU 的初始寄存器状态（32 位平坦保护模式）仍是 `vcpu_arch_reset` 里写 VMCB 的常量。VMX 写 VMCS 时对照 ACRN `init_vcpu_protect_mode_regs`；如果两边重复，再加一个 `x86_guest_boot_entry` 访问函数。
- `vintr.c` 和 `vm_x86.c` 没有链接到假后端，它们不依赖 SVM 这一点只由 `x86-vendor` 检查规则保证。主机测试也没有覆盖 MMIO 路径：`gpa_read` 只接受 4 GB 以下的 hpa，PIE 主机程序要专门安排才能测。MMIO 的端到端由 QEMU 的 mmio 场景和两个 Linux gate 覆盖。
- CPUID 策略按 AMD 调过（例如 leaf 4 的核数没有改写）。Intel guest 的 CPUID 归 VMX 移植。
- 二级页表策略（见“设计决定”）：VMX 落地时再决定是否抽接缝。
- `struct vcpu_arch` 的 `vmcb` 字段名带着 SVM 的名字。VMX 会在同一个结构里放自己的 VMCS 指针。改名等到 VMX 开工时再做，那时才知道它需要哪些字段。
- `X86=vmx` 仍然无法构建（ADR-0032：Intel 最后做）。

## 验证

- `make host-test`（含新的 `x86_vmexit_test`）、`make check-arch-boundary`（含 `x86-vendor` 规则及其回归测试）。
- `make test-x86`（7 个场景）、`make test`、`make test-x86-linux`、`make test-x86-dm`、`make test-linux`：结果见“门禁记录”。

## 评审

独立评审由后台 subagent 完成，风险级别 R2：异常与中断投递的代码换了位置。评审逐行对照 `HEAD:svm.c`，结论是没有行为回归，没有阻塞问题。

| # | 级别 | 发现 | 处理 |
|---|---|---|---|
| 1 | 重要 | 接缝没有写明访问函数会对不在本 pCPU 上的 vCPU 调用（io 完成、SIPI、IPI 唤醒）。VMX 若直接用 VMREAD/VMWRITE 就会出错 | 调用约定写进 `vendor.h` 与 §8.1，并记入“已知缺口”；SVM 不受影响 |
| 2 | 重要 | `arch-hook-contract.md` 和 `architecture-x86.md` 有几处仍说代码在 svm.c | 全部改为新的文件和函数 |
| 3 | 小 | 接缝表里 CPL 的 ACRN 出处写错 | 改为 `guest/guest_memory.c`，并注明 `is_hypercall_from_ring0` |
| 4 | 小 | “先调用 `x86_vm_boot_prepare`”与实际顺序不符 | 改为“配置检查之后、建二级页表之前” |
| 5 | 小 | vCPU 的初始寄存器状态仍在 svm.c，却没有列为缺口 | 列入“已知缺口”与 §8.1，注明对照 ACRN `init_vcpu_protect_mode_regs` |
| 6 | 小 | `x86-vendor` 规则查不到 `->vmcb` / `->npt_root`，grep 出错时也当作没有命中 | 加上字段规则和 2 个回归反例；grep 返回 2 时报错退出 |
| 7 | 小 | 主机测试只覆盖 `vmexit.c` 的一部分，文档说得过头 | 收窄文档说法，缺口记录在案（MMIO 由 QEMU 场景覆盖） |
| 8 | 细节 | 改写清单不全 | 补上：取指用的 EFER、CS.D 的读取时机、MSR 方向的解码 |
| 9 | 细节 | 缺空行、测试依赖执行顺序、§8.1 漏了 `resume`/`put`/`block` | 都已修正；Intel guest 的 CPUID 记入缺口 |

评审确认没有问题的部分：
- 逐个函数的等价性（含锁与顺序）、日志文字逐字节一致；
- 两种构建配置下四个文件都能在 `-Werror` 下编译，没有重复的强符号；
- 留在 svm.c 的只有厂商编码，或已列为缺口的部分；
- CPUID 策略放在 common 是合适的。

## 门禁记录

- 搬移后完整跑了一轮，全部通过：
  - `make host-test`（47 项）、`make check-arch-boundary`；
  - `make test-x86` 7/7、`make test`；
  - `make test-x86-linux`（io_req 1393，`unhandled 0`）；
  - `make test-x86-dm`（VM2 `/init` 8 s，INTx 1/79，重启后 7 s 重新执行 `/init`，io_req 3033，`unhandled 0`）；
  - `make test-linux`。
- 评审之后改的是注释、检查规则、测试，以及 svm.c 的一个空行。之后重跑了 `test-x86` 和 `make test`，并对每个提交单独做了检查（host-test、stub、`make dm`、`make dm-x86`、boundary）。
