# HV-053 片 B：x86 MMIO 指令解码与模拟 —— 设计

> 日期：2026-12-02。Linear [H-255](https://linear.app/jamestam/issue/H-255)（HV-053 片 B，批次 AMD-Core）。
> 前置：片 A（`1f1d300`，PIO 总线与 16550）、HV-046/AMD（NPT、`npt_lookup`）。时间盒：≤ 1.5 天（H-255 切片评论）。
> 风险等级 **R2**：guest 可控的指令字节进入解析器，guest 页表由 guest 写；不改二级页表。总线越界检查（关卡① 1）关乎隔离，
> 按 R3 的标准审。

## 目标与范围

guest 访问一个 VM 总线上注册了设备、但 NPT 里没有映射的 GPA 时，NPF 退出要变成一次 MMIO 访问：解码出宽度、方向与
寄存器，分发到该 VM 的 MMIO 总线（XL-012），完成后写回寄存器、RIP 前进。

**做**

1. **移植 ACRN `instr_emul` 的解码器**（`arch/x86/guest/instr_emul.c`，来自 FreeBSD bhyve，BSD-2-Clause，版权
   Sandvine / NetApp / Intel）到 `arch/x86/common/instr_emul.c`：前缀（66 / 67 / F2 / F3 / 段超越 / REX）、操作码表、ModRM、
   SIB、位移、立即数、moffset。保留原版权头与许可正文，SPDX 写 BSD-2-Clause；`instr_emul.h` 的 `struct x86_insn` 取自 ACRN
   头文件（NetApp / Intel，BSD-2-Clause），同样处理；`NOTICE` 登记上游 commit `14d244b99`（ADR-0031 Consequences：移植的
   文件保留版权行、登记来源 commit）。相对 ACRN 的改动：读调用方取好的字节缓冲；寄存器是 `u64 gpr[16]`；C6 / C7 只认 /0；
   REP 只用于 STOS；**16 位寻址的 ModRM 一律拒绝**（ACRN 把它当 32 位表读，长度会错，RIP 落到指令中间）；去掉 GVA 检查
   （NPF 在硬件自己的检查之后）。
2. **模拟**：移植 ACRN 的 `emulate_mov`（88 / 89 / 8A / 8B / A1 / A3 / C6 / C7）、`emulate_movx`（0F B6 / B7 / BE）、
   `emulate_stos`（AA / AB，含 REP）。操作码表只留这三类；其余（SUB、CMP、AND、OR、TEST、Group 1、BT、XCHG、MOVS）以及
   ACRN 本来就没有的 0F BF、A0、A2 解码即失败。Linux 的 `readl / writel / ioread* / iowrite*` 编出来是 MOV（88 / 89 / 8A / 8B
   加 66 / REX.W），xAPIC、IOAPIC、HPET、virtio-mmio 驱动都走它们；`memset_io` 是 `rep stosb` 或 MOV 循环；只有
   `memcpy_toio / memcpy_fromio`（`rep movs`）不在内。`ponytail:` 注记：触发条件是 HV-054 的 Linux 出现
   “instruction not emulated” 行。
3. **取指**（`arch/x86/common/guest_fetch.c`，纯 C，读 guest 物理内存用回调，host-test 直接测）：TCG 没有 DecodeAssists，
   要自己读。线性地址 = RIP（64 位模式）或 (CS.base + RIP) mod 2³²；CR0.PG = 0 时线性地址即 GPA；EFER.LMA = 1 时走 guest 的
   四级页表（1 GB / 2 MB / 4 KB 叶子，只看 P 与 PS，不查 U/S、NX——guest 刚执行到这条指令）；32 位、PAE、LA57 分页拒绝。最多
   15 字节，逐页翻译；下一页翻译或读取失败就返回已读到的字节，解码器只在真的需要更多字节时才失败。svm.c 的读回调经
   `vm_arch_gpa2hpa`（持 `npt_lock`）换成 HPA，再经 hypervisor 的恒等映射读；**HPA 超过 4 GB 一律拒绝**（`head.S` 只恒等
   映射 4 GB）。`ponytail:` 注记：假定 guest 的代码与页表都在 4 GB 以下的 RAM 里（静态 VM 只有这些）；DM 往 guest 里映射
   设备内存或 4 GB 以上的 RAM 时，按区域类型限制读取。
4. **NPF → MMIO**：`EXITINFO1` 的 P = 0（不存在）、ID = 0（不是取指）、第 32 位 = 1（最终 GPA 出错；第 33 位是 guest 页表遍历中
   出错）、不在投递事件（`EXITINTINFO.V` = 0：投递中断时栈或 IDT 落在设备上，RIP 是被打断的指令，不是这次访问）且
   `mmio_bus_has(vm, gpa)` 时走 MMIO；其余仍按 HV-046/AMD 打印 `SVM NPF` 并停 vCPU（guest 页表放在设备里也走这条）。
   方向以解码出的操作码为准，与 `EXITINFO1.RW` 不一致（如另一个 vCPU 改了代码）就拒绝。
5. **总线越界**（关卡① 1）：x86 允许非对齐访问，8 字节写在区域最后一个字节上会让处理函数越过自己的缓冲。`bus_dispatch`
   拒绝 `addr + size > base + len` 的访问（两条总线都适用；arm64 的访问天然对齐不受影响），记入 ADR-0006 HV-053 片 B 修订。
6. **完成**：解码结果存在 svm.c 的 `mmio_pend[vm][vcpu]`（同 `vmcb[][]` 的做法）。写：先在寄存器副本上模拟（算出写入值，STOS 还更新 RDI /
   RCX）再分发，设备接受后才把副本写回（停 vCPU 时寄存器保持原样）；读：先分发，再用读到的值模拟（写回寄存器）。之后 RIP += 解码长度，REP 未完时 RIP 不动（重新执行，ACRN
   `vcpu_retain_rip`）。REP STOS 遇到 RCX = 0 不会产生访问，只可能是别的 vCPU 改了代码，模拟返回失败、停 vCPU。
   `vcpu_arch_io_complete` 与 arm64 同形：查并清 `io_wait.active`，调同一个完成函数；校验都在退出时做，这里不会失败（它跑在
   Service VM 的 pCPU 上，不能去停别人的 vCPU）。x86 还不转发 io_req，所以目前不会被调用；`mmio_pend` 不需要在复位 / 销毁时清，
   所有使用者都先看 `io_wait.active` 或在同一次退出里用完。端口 I/O 仍在 IOIO 退出里同步完成（片 A 说的“复用 RAX 合并”等
   AMD-DM 转发 PIO 时再做）。**RIP 一律用解码长度，不用 nRIP**：APM 只对指令拦截保存 nRIP，NPF 不是指令拦截；TCG 也没有 NRIPS。
7. **失败一律停 vCPU 并打印一行**（取指失败、解码失败、方向不一致、设备失败）：
   `[hv] SVM MMIO: VM<n> gpa=0x<g> rip=0x<r> vcpu=<i>: <原因>, vCPU parked`。ACRN 在这些地方注入 #PF / #UD；`ponytail:`
   注记，触发条件是 HV-054 的 Linux 需要（与 HV-046/AMD 的 NPF 停 vCPU 同一取舍）。

**不做**：io_req 转发给 DM（AMD-DM）；`MOVS`（两个内存操作数）；GVA 规范性 / 段界限检查（ACRN `instr_check_gva`，硬件在
NPF 之前已经检查过）；DecodeAssists 的指令字节（有了再用，不依赖）。

## 设计

```mermaid
sequenceDiagram
    participant G as guest
    participant S as svm.c（NPF）
    participant F as common/guest_fetch.c
    participant D as common/instr_emul.c
    participant B as common/io/mmio.c（MMIO 总线）
    G->>S: mov %eax, (dev) → #VMEXIT(NPF), P=0, 第 32 位
    S->>F: CR0/CR3/CR4/EFER, 线性 RIP → 至多 15 字节（读回调：gpa2hpa，< 4 GB）
    F-->>S: 指令字节
    S->>D: x86_insn_decode(模式, CS.D) → 宽度；x86_insn_writes → 方向
    alt 写
        S->>D: x86_insn_emulate → 写入值（STOS：RDI / RCX）
        S->>B: mmio_bus_dispatch(vm, acc)（越界即拒绝）
    else 读
        S->>B: mmio_bus_dispatch(vm, acc)
        S->>D: x86_insn_emulate(读到的值) → 写回 GPR
    end
    S->>S: RIP += 长度（REP 未完不动）
```

```mermaid
flowchart LR
    SVM["arch/x86/svm/svm.c<br/>NPF、读回调、完成"] --> EMU["arch/x86/common/instr_emul.c<br/>解码 + MOV / MOVX / STOS（移植 ACRN）"]
    SVM --> GF["arch/x86/common/guest_fetch.c<br/>guest 页表遍历、取指"]
    SVM --> NPT["vm_arch_gpa2hpa<br/>npt_lookup + npt_lock"]
    SVM --> BUS["common/io/mmio.c<br/>MMIO 总线"]
    HC["common/hypercall.c<br/>HC_IO_REQ_DONE"] -->|vcpu_arch_io_complete| SVM
```

- 两个纯函数模块，寄存器与内存都由调用方传入，host-test 直接编同一份源文件：
  - `int x86_insn_decode(struct x86_insn *, const u8 *bytes, u32 n, enum x86_cpu_mode, bool cs_d)`：内存操作数宽度
    （1 / 2 / 4 / 8）或 -1；`bool x86_insn_writes(...)`；`int x86_insn_emulate(..., u64 gpr[16], u64 rflags, u64 *val, bool *repeat)`；
  - `u32 x86_insn_fetch(const struct x86_paging *, x86_gpa_read_t, void *ctx, u64 gla, u8 *buf, u32 max)`。
- svm.c 调用模拟前把 VMCB 的 RAX、RSP 填进 `v->regs.gpr` 的空槽，模拟后写回 VMCB。
- CPU 模式：EFER.LMA 且 CS.L → 64 位；EFER.LMA 且非 CS.L → 兼容；CR0.PE → 保护；否则实模式。CS.L / CS.D 取 VMCB 段属性
  第 9 / 10 位。

## 设计模式检查（GoF）

- 没有合适的 GoF 模式：解码器是 ACRN 的表驱动解析（操作码表 + 按类型 switch），照搬，不再包一层（关卡① 17：原先写的
  “Interpreter”不贴切）。
- **Template Method** 不用：读 / 写两段顺序只有一处调用者（svm.c），直接写成顺序代码。
- 复用：XL-012 的 MMIO 总线、HV-046/AMD 的 `vm_arch_gpa2hpa`、arm64 的 `io_wait` 完成约定、片 A 的 32 位写清高位语义
  （ACRN 的 `vie_update_register` 一致）。
- 取指单独成模块而不是留在 svm.c：只为能 host-test（4 KB / 1 GB 叶子、跨页、半截取指，QEMU guest 用的都是 2 MB 页）；
  Intel 后端来时直接复用。

## 测试

- **host-test `instr_emul_test`**（bhyve / ACRN 的测试思路：给字节，查长度、宽度、方向与字段，再在寄存器文件上模拟）：
  - 64 位：88 / 89 / 8A / 8B（REX.W / R / B，AH 与 SPL、BPL 的区别）、A1 / A3（moffs64、67 下 moffs32 不做符号扩展）、C6 / C7
    （imm32 在 REX.W 下符号扩展、imm16）、0F B6 / B7 / BE（零 / 符号扩展到 16 / 32 / 64 位）、AA / AB（DF、REP 计数、67 下的
    ECX / EDI）、SIB、disp8 / disp32、无基址 disp32、负位移、RIP 相对、段超越、四个前缀；
  - 32 位保护模式、16 位代码段（CS.D = 0）、实模式；16 位寻址的 ModRM 被拒（`67 89 08` 在 32 位模式、`89 08` 在 16 位模式），
    加了 67 的 32 位寻址可以；
  - 拒绝：mod = 3、表外操作码（01、83、87、A0、A2、A4、A5、0F BF）、C7 /1、MOV 上的 REP、五个前缀、字节不够、超过 15 字节。
- **host-test `guest_fetch_test`**：分页关闭；1 GB / 2 MB / 4 KB 叶子；NX 位被忽略；跨 4 KB 且两页不连续（每次读不跨页）；下一页
  不存在或不是 RAM 时只返回前半截；PML4 项的 PS 不当叶子；上三级缺失；无长模式、LA57 拒绝。
- **host-test `mmio_test`**：越过区域末端的访问（两条总线）不到处理函数，恰好到末端的可以。
- **场景 `mmio`**（`make test-x86` 第五次运行）：`svm_x86` 测试构建（svm_xvm2 + `CONFIG_X86_MMIO_TESTDEV`，同 arm64 `svm_serror`
  的测试钩子做法）在每个 VM 的 MMIO 总线上挂测试设备（`tests/x86/mmio_testdev.h`，GPA 0x3F000000，在 guest 的 1 GB 恒等映射内、
  RAM 之外）：0x00–0xFF 暂存，0x100 是 LAST（上一次暂存访问的宽度与方向）。VM0 装 `mmio`，VM1 装 `mmio1`（同一份代码）。
  guest 用上面各类指令读写它，R12 收集失败位：错误的写宽度会改坏相邻字节，错误的读宽度从 LAST 看出来；目标寄存器先填满
  （含 63:32）；用非零偏移。之后 VM0 对设备做一次 `addl`（被拒，停 vCPU），VM1 把一个页目录项指向设备里的“页表”再访问
  （guest 页表遍历出错，第 33 位，必须走 NPF 停机而不是 MMIO）。期望：`done VM0 (x1=0x0)`、`done VM1 (x1=0x0)`、
  `SVM MMIO: VM0 … instruction not emulated`、`SVM NPF: VM1 gpa=0x3f000000 info=0x2000000…`；禁止 `SVM exit 0x`、
  `SVM NPF: VM0`、`SVM MMIO: VM1`、`device failed`、`does not match`、`not readable`。
- **变异**（QEMU）：长度少 1；读不写回；32 位写不清高位；宽度一律 8；MOVSX 当 MOVZX；STOS 不更新 RDI；REP 每次都前进 RIP；
  AH 当 SPL；不合 REX.R；SIB 丢 disp8；立即数 / 位移不做符号扩展；不看第 32 位（页表遍历出错当 MMIO）。方向不一致的检查只在
  另一个 vCPU 改代码时触发，QEMU 场景造不出来，靠评审。

## 已知限制

- 只有 MOV / MOVZX / MOVSX（字节）/ STOS；0F BF、A0、A2、MOVS 与 ALU 指令停 vCPU，不注入 #UD。
- 取指只支持分页关闭与四级长模式分页；guest 页表读失败停 vCPU，不注入 #PF；guest 代码与页表须在 4 GB 以下的 RAM。
- 从 RAM 跨进设备区的访问按 NPF 的 GPA 整宽分发；越过设备区末端的访问停 vCPU。
- 32 位模式下 RIP + 长度不回绕到 32 位；不清中断影子（同 `skip()`；HV-042/AMD 片 B1 已去掉，`rip_to()`）；单步 #DB 会丢（同片 A）。代码里的 `ponytail:` 注记在
  `mmio_park` 上。
- `make test-x86` 五次运行都用 `svm_x86` 构建（多一个测试设备）；不带它的 `svm_xvm2` 只差 `#ifdef`，不再单独上 QEMU。
- 测试设备两个 VM 用同一套数据，VM 之间的总线隔离由 `mmio_test` 覆盖。
- 只在 TCG 上验证。

## 验收（片 B）

- `make test-x86` 五次运行全绿（含 `mmio.txt`）；host-test 绿（含 `instr_emul_test`、`guest_fetch_test`）；`make test`（ARM）、
  `make test-linux`、`check-arch-boundary`、`test-x86-stub` 不变绿。

## 关卡① 评审（2026-12-02，独立评审，approve with changes）

4 major / 8 minor / 5 nit，全部处理：

1. 非对齐访问越过区域末端，处理函数写出自己的缓冲 → `bus_dispatch` 加越界检查，`mmio_test` 补用例，测试设备自己也查。
2. 16 位寻址按 32 位 ModRM 表解码，长度错 → 拒绝，host-test 补用例。
3. 取指经恒等映射读 HPA 无上界（4 GB 以上会 host #PF，设备内存会被 WB 读）→ 读回调拒绝 ≥ 4 GB，`ponytail:` 注记。
4. 取指 / 页表遍历没说清、没测到（4 KB、1 GB、跨页、半截）→ 抽成 `guest_fetch.c`，host-test 全覆盖；行为写进范围决定 3。
5. “不看 P 位”的变异是空的，第 32 位没测 → VM1 造一次 guest 页表遍历出错（第 33 位）；变异改成“不看第 32 位”。
6. 不加锁的理由写错 → 直接用持锁的 `vm_arch_gpa2hpa`。
7. 写路径没有“没有访问”的结果（REP STOS 遇 RCX = 0）→ 模拟返回失败、停 vCPU。
8. `vcpu_arch_io_complete` 契约不清 → arm64 同形（`io_wait.active`），存储、复位、不可失败都写进范围决定 6；契约表更新。
9. 许可：上游是 BSD-2-Clause，头文件也要 → 两个文件都 BSD-2-Clause 加原版权，`NOTICE` 登记，含二进制分发条款。
10. 文档没列 → 契约表（`vcpu_arch_io_complete`、`vm_arch_devices_init`、`vcpu_arch_run`、`vm_arch_mem_region`）、
    `architecture-x86.md`、ADR-0006 片 B 修订。
11. 范围缺口要写明 → 0F BF / A0 / A2 / MOVS 进已知限制并有拒绝用例；`ponytail:` 触发写明 Linux 用哪些指令。
12. 读宽度错在暂存设备上看不出来等 → 测试设备加 LAST 寄存器；非零偏移；目标寄存器先填满；拒绝行写明 VM。两个 VM 用不同数据
    没做，记入已知限制。
13. 非 64 位模式线性地址截到 32 位 → 已做（RIP + 长度不回绕记入已知限制）。
14. C6 / C7 只认 /0 → 已做。
15. 中断影子 → 已知限制。
16. RAM 跨进设备区 → 已知限制；取指类 NPF（ID 位）明确排除。
17. GoF 名称 → 改为“没有合适的模式”。

## 关卡② 评审（2026-12-02，独立评审，approve with changes）

0 blocker / 0 major / 5 minor / 4 nit，全部处理：

1. 投递事件时的 NPF（栈 / IDT 在设备 GPA 上）会把被打断的指令当访问模拟 → 谓词加 `EXITINTINFO.V` = 0，走原 NPF 停机（KVM 同样拒绝）。
2. 范围决定 7 说的 `ponytail:` 注记代码里没有 → 加在 `mmio_park` 上，含 RIP 不回绕与中断影子。
3. `do_msr` 上“等 HV-053 解码器”的注记过时 → 改为“没有 NRIPS 的主机上出现带前缀的 CPUID / MSR 时解码它们”。
4. 测试空洞（变异不被抓）→ 补：CR3 带 PCID、2 MB 叶子带 PAT 位（偏移选在第 12 位为 0 处）、表项带 NX、经 PML4[1] 的索引宽度、
   REX.B 的 SIB base 13 无基址、67 下 RCX 高半部的 REP 计数。六个变异现在都失败。
5. 提交拆分：越界检查让旧的 `mmio_test` 0x10FF / 4 字节断言失败 → 那一行随功能提交，新的越界用例进测试提交。
6. 写路径设备失败时 RDI / RCX 已前进 → 在副本上模拟，设备接受后再写回。
7. `size` 在 `n == 0` 检查前算 → 挪到检查之后。
8. 契约表 `vm_arch_gpa2hpa` 的调用方补上 svm.c 的取指。
9. `svm_xvm2` 不再单独上 QEMU → 记入已知限制。
