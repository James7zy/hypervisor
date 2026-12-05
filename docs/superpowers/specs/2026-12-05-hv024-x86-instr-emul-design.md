# HV-024/x86：MMIO 指令模拟补齐（SUB、CMP、AND、OR、TEST、Group 1、BT、XCHG、MOVS）

**状态**：实现完成，门禁见「结果」，待关卡② 审查（2026-12-05）。
**架构覆盖**：x86（`arch/x86/common`，AMD SVM 与 Intel VMX 共用）；两个后端各加 RFLAGS 写访问和带权限的第二阶段查询，
共用的 NPT/EPT 遍历（`svm/npt.c`）加一个按叶子权限查询的入口。通用代码与 ARM 不改。
**时间盒**：4 小时。
**风险等级**：R2（异常路径上的指令模拟、guest 寄存器与 RFLAGS 写回；MOVS 由 hypervisor 代写 guest RAM，涉及地址边界）。

## 现状

- `instr_emul.c`（HV-053 片 B，移植 ACRN）只解码 MOV、MOVZX / MOVSX、STOS。guest 对 MMIO 用 SUB、CMP、AND、OR、
  TEST、Group 1（0x80 / 0x81 / 0x83）、BT、XCHG 或 MOVS 时解码失败，vCPU 被停（`instruction not emulated`）。
- `vmexit.c` 的 `x86_exit_mmio` 只有两种访问形状：存（先模拟出值，再写设备）和取（先读设备，再模拟）。
  没有读-改-写，没有 RFLAGS 写回，也没有“另一侧是 guest RAM”的指令。

## 决定

### 1. 解码：沿用 ACRN 的表，补齐它的缺口

一字节表加 `08 09 23 2B 39 3B 80 81 83 84 85 86 87 A4 A5`，二字节表加 `0F BA`，与 ACRN `instr_emul.c` 的表项一致。
与 ACRN 不同的几处（都是 ACRN 的缺陷或本工程的安全约束）：

| 项 | ACRN | 本片 |
|---|---|---|
| 0x80、0x84、0x86 的操作数宽度 | 0x80 没有 BYTE_OP，内存访问按 opsize（4 字节）；0x84 的寄存器按 64 位读，不认 %ah..%bh；0x86 没有 BYTE_OP | 三者都是字节操作，寄存器经 `vie_read_bytereg` |
| Group 1 / Group 8 的 /reg | 模拟时才分派，/0 /2 /3 /5 /6 走到 `default` 返回 `EINVAL`（还是正值） | 解码时检查：Group 1 只收 /1 OR、/4 AND、/7 CMP，并直接改写成对应 op_type；0F BA 只收 /4 BT |
| 0x08 | 表里有，`emulate_or` 没有分支 | 模拟 |
| XCHG | 只在 split-lock 模拟里用，MMIO 返回错误 | 模拟：读旧值、写寄存器值、旧值进寄存器 |
| LOCK（0xF0） | 不认前缀，解码失败 | 接受并忽略（见决定 4） |
| MOVS 的段 | 读 DS（或覆盖段）/ ES 的段描述符算线性地址 | 只在 64 位模式、无 FS / GS 覆盖时接受，段基址为 0；其他模式解码失败（`ponytail:`） |
| REP | F3 / F2 只对 STOS、MOVS 有意义 | 相同，其他指令带 REP 解码失败 |

ACRN 表里没有的形式（0A、0B、20–22、28–2A、38、3A，Group 1 的 ADD / ADC / SBB / SUB / XOR，BT r、BTS / BTR / BTC）
仍然解码失败，`instr_emul.c` 文件头的 `ponytail:` 注释列出它们和扩展条件。

### 2. 访问形状：读 → 模拟 → 写

`x86_insn_emulate` 的约定改成“在操作数的读与写之间运行”：`*val` 进来是读到的值，出去是要写的值；RFLAGS 改成
`u64 *rflags` 入出参数。每条指令对 MMIO 操作数做什么由两个查询给出：

| 指令 | `x86_insn_reads` | `x86_insn_writes` |
|---|---|---|
| MOV 存（88 89 A3 C6 C7）、STOS | 否 | 是 |
| MOV 取、MOVZX / MOVSX、SUB（2B）、CMP、TEST、BT、AND r, r/m（23） | 是 | 否 |
| OR（08 09 80/1 81/1 83/1）、AND r/m, imm（80/4 81/4 83/4）、XCHG | 是 | 是（读-改-写） |
| MOVS | 由故障方向定 | 由故障方向定 |

MOVS 的一侧是故障命中的 MMIO，另一侧是 guest RAM：写故障说明目的是 MMIO，源（RSI）在 RAM；读故障反之，
目的（RDI）在 RAM。`x86_insn_movs_ram` 给出 RAM 一侧的线性地址（按地址宽度截断）。

`x86_exit_mmio` 的顺序：

1. 取指、解码，按上表分类；故障方向与指令不符就停 vCPU（“另一个 vCPU 改了代码”的检查保留）。读-改-写
   两个方向都接受：TCG 的 SVM 先报读，VMX 可能报写。
2. MOVS：RAM 一侧的线性地址经 guest 页表转换（决定 5），失败就停，任何访问都还没有发生。
3. 本地设备（vLAPIC 或 MMIO 总线）且需要读：先读设备。MOVS 写 MMIO：先读 guest RAM。
4. 需要写，或设备在 DM：在寄存器副本上模拟。
5. 需要写：写设备，成功后副本（寄存器与 RFLAGS）才成为 guest 的。
6. 只读的指令：`mmio_finish` 在副本上模拟，MOVS 写 guest RAM，成功才提交；失败什么都不改，RIP 不动。
7. RIP 越过指令，除非 REP 还有剩余（RIP 不动，guest 再执行一次、再故障一次，与 STOS、ACRN 相同）。

DM 的设备一次往返只能做一次访问：读-改-写到 DM 设备时停 vCPU（`read-modify-write not forwarded`，`ponytail:`，
DM 设备遇到时再把写串到读的完成上）。DM 的取先在副本上试模拟，保证 `vcpu_arch_io_complete` 里的 `mmio_finish`
不会失败（替换原来“没有会失败的取”的 `ponytail:` 注释）。

### 3. RFLAGS：按 SDM 公式计算

ACRN 的 `getcc` 在宿主上执行一条 SUB 再 `pushfq` 取标志。本片按 SDM 的定义算 x − y 的六个状态标志
（CF 借位、PF 低字节偶数个 1、AF 第 3 位借位、ZF、SF、OF 符号不同且结果随减数），模拟器保持纯 C，
主机测试拿真实 CPU 对照它（决定 6）。更新方式与 ACRN 的 `vie_update_rflags` 相同：先清掉六个状态位，再按指令
置位：

- SUB、CMP：六个都按 x − y。
- AND、OR、TEST：CF、OF 清零，ZF、SF、PF 按结果；AF 在 SDM 里未定义，清零（与 ACRN 相同）。
- BT：只改 CF，其他保持（ZF 不受影响，其余未定义）。
- XCHG、MOV、MOVS、STOS：不改。

后端新增 `x86_guest_set_rflags`（SVM：VMCB RFLAGS；VMX：`vmx_reg_set(VMX_RFLAGS)`，进入前写回 VMCS）。

### 4. LOCK 忽略

LOCK 前缀接受并忽略。模拟的读-改-写对另一个 vCPU 访问同一设备寄存器不是原子的；本工程的 MMIO 设备都是
hypervisor 内的软件模型，没有依赖原子性的。真需要时在设备总线上为这一对访问加锁。

### 5. MOVS 的 guest RAM 一侧

- **地址转换**：`guest_fetch.c` 的 `gla2gpa` 改为对外的 `x86_gla2gpa`，多两个参数 `write`、`user`：每一级都要
  U（CPL 3 时）和 RW（写，且是用户态或 CR0.WP=1），地址必须规范（canonical）。目的操作数还没被 CPU 检查过
  （CPU 在源上就故障了），所以要查写权限；取指仍不查（参数为 false，行为不变）。SMAP / SMEP / 保护键不查
  （`ponytail:`：只影响 guest 自己的内核）。
- **跨页**：RAM 操作数跨 4 KB 页时停 vCPU（`ponytail:`，非对齐元素出现时再拆）。
- **第二阶段权限**（关卡② 后加入，见下）：GPA 经后端新增的 `x86_gpa2hpa(m, gpa, write, &hpa)` 转换，它在后端自己的
  锁下调共用遍历 `npt_lookup_access(fmt, root, gpa, write, &hpa)`：写（MMIO → RAM）要求叶子带格式的 W 位
  （NPT 的 RW、EPT 的 W），读不检查——两种格式的每个叶子都可读（`npt_attr_from_prot` 要求 R，EPT 叶子恒置 R），
  没有“不可读”的映射可查。Service VM 用 `HC_MEM_OP_PROTECT` 写保护的页因此不会被 hypervisor 代写；真实硬件上 guest
  会得到 NPF / EPT violation（Service VM 可见），这里停 vCPU，与其他失败一样（ACRN 式的异常注入仍是既有 `ponytail:`）。
  检查做两次：退出时（任何访问之前）和真正写 RAM 时（DM 应答期间页可能被改保护）。
- **RAM 边界**：HPA 还必须落在本 VM 配置的 RAM 分区里（后装 VM 用 Service VM 的分区，即 DM 给它的页），
  与 ARM `guest_insn_fetch` 同一条规则。第二阶段同样映射的设备窗口、io_req 页等都被拒绝。

### 时序

```mermaid
sequenceDiagram
    participant G as guest vCPU
    participant B as 后端（SVM / VMX）
    participant X as x86_exit_mmio
    participant F as guest_fetch.c
    participant E as instr_emul.c
    participant D as vLAPIC / MMIO 总线
    participant R as guest RAM（MOVS）

    G->>B: 访问未映射的设备 GPA（NPF / EPT violation）
    B->>X: x86_exit_mmio(v, gpa, fault_write)
    X->>F: x86_insn_fetch(RIP)
    X->>E: x86_insn_decode → 大小；reads / writes / movs_ram
    alt 故障方向不符（非读-改-写）
        X-->>G: 停 vCPU
    end
    opt MOVS
        X->>F: x86_gla2gpa(RSI 或 RDI, write, user)
        X->>B: x86_gpa2hpa(gpa, write)：第二阶段叶子允许该访问
        X->>X: ram_hpa：在 VM 的 RAM 分区内
    end
    alt 需要读
        X->>D: 读（acc.is_write = false）
        D-->>X: 值
    else MOVS 写 MMIO
        X->>R: 读源元素
    end
    alt 需要写
        X->>E: x86_insn_emulate(副本 g, rflags, val)
        X->>D: 写 val
        X->>B: 提交 g、x86_guest_set_rflags
    end
    X->>X: mmio_finish(val)
    opt 只读
        X->>E: x86_insn_emulate(副本)
        opt MOVS 读 MMIO
            X->>R: 写目的元素
        end
        X->>B: 提交寄存器与 RFLAGS
    end
    X->>B: RIP += 长度（REP 未完时不动）
```

### 结构

```mermaid
classDiagram
    class instr_emul_c {
        +x86_insn_decode(insn, bytes, n, mode, cs_d) int
        +x86_insn_reads(insn) bool
        +x86_insn_writes(insn) bool
        +x86_insn_movs_ram(insn, gpr, mmio_write, gla) bool
        +x86_insn_emulate(insn, gpr, rflags, val, repeat) int
        -one_byte_opcodes[256]
        -two_byte_opcodes[256]
        -group1_op[8]
        -emulate_mov()
        -emulate_movx()
        -emulate_alu()
        -emulate_bittest()
        -emulate_xchg()
        -emulate_string()
        -getcc(size, x, y) u64
    }
    class guest_fetch_c {
        +x86_gla2gpa(pg, rd, ctx, gla, write, user, gpa) bool
        +x86_insn_fetch(pg, rd, ctx, gla, buf, max) u32
    }
    class vmexit_c {
        +x86_exit_mmio(v, gpa, fault_write)
        +vcpu_arch_io_complete(v, value)
        -mmio_finish(v, value) int
        -mmio_local(v, acc) int
        -movs_ram(v, c, gla, n, write, gpa) bool
        -ram_hpa(v, gpa, n, write, hpa) bool
        -ram_copy(v, gpa, val, n, to_guest) bool
        -gpr_commit(v, g, rflags)
    }
    class vendor_h {
        <<backend>>
        +x86_guest_rflags(v) u64
        +x86_guest_set_rflags(v, val)
        +x86_gpa2hpa(m, gpa, write, hpa) int
    }
    class npt_c {
        +npt_lookup(root, gpa, hpa) int
        +npt_lookup_access(f, root, gpa, write, hpa) int
    }
    vendor_h ..> npt_c : SVM / VMX 在各自的锁下调用
    vmexit_c ..> instr_emul_c : 解码、分类、模拟
    vmexit_c ..> guest_fetch_c : 取指、MOVS 地址转换
    vmexit_c ..> vendor_h : 寄存器、RFLAGS、CPL
```

## 关卡② 决定（架构师，2026-12-05）

第一次交付把“第二阶段的 W 位”留作 `ponytail:`，触发条件写的是“DM 真有只读映射时”。审查指出条件已经成立：
`HC_MEM_OP_PROTECT` 在两个后端都能改单页的 NPT/EPT 属性，guest 可以让 MOVS 把 MMIO 的值写进 Service VM 写保护的页，
由 hypervisor 代为完成——绕过保护。裁定为 blocking，修复如决定 5：

- 权限来自后端自己的遍历：共用的 `npt_lookup` 拆出 `npt_lookup_access`，按传入格式的 `w` 位判断；SVM、VMX 各在
  自己的锁下包一层 `x86_gpa2hpa`（`vendor.h`，x86 内部接缝）。没有新增跨架构钩子，`vm_arch_gpa2hpa` 不变。
- 选 vendor 钩子而不是在 `vmexit.c` 里直接调 `npt_lookup_access`：表的锁（`npt_lock` / `ept_lock`）和格式
  （`npt_fmt_svm` / `ept_fmt`）都是后端私有的。
- 读方向没有可检查的位（见决定 5），因此“不可读的源”没有测试；如果将来加入不可读映射，`npt_lookup_access` 是唯一要改的地方。

## 设计模式检查

- **沿用**：表驱动解码（ACRN / bhyve 的 `one_byte_opcodes` / `two_byte_opcodes`，GoF 里接近 Flyweight 的共享描述符），
  按 `op_type` 的 `switch` 分派，与 ACRN `emulate_instruction` 同形；后端访问函数（ADR-0032 的接缝，Template Method
  的原语）只加一个 `x86_guest_set_rflags`。
- **合并**：ACRN 的 `emulate_sub / cmp / and / or / test / group1` 合成 `emulate_alu`：它们只差运算符、操作数顺序
  和结果去向，三处用 `opcode` 判断即可；STOS 与 MOVS 合成 `emulate_string`（同一套 DF、REP、RCX 逻辑）。Group 1 在解码时
  改写成 OR / AND / CMP，`emulate_group1` 不再需要。
- **放弃**：
  - 表项里放函数指针（Strategy / Command）：表项与 `switch` 一一对应，指针只多一层间接，ACRN 也不用。
  - 模拟器回调读写内存（ACRN 的 `vie_mmio_read/write` 直接读 vCPU 的 io_req；KVM 的 `x86_emulate_ops` 回调表）：
    DM 的访问是异步的，回调要么阻塞要么拆成状态机。“在读与写之间运行”的约定让模拟器保持纯函数，
    调用方按上表安排访问，主机测试直接驱动。
  - 一般化的多次访问状态机（KVM 的 `emulate_ctxt` 可重入执行）：只有 DM 的读-改-写需要，今天拒绝即可。

## 与参考实现的差异

| | ACRN | KVM | Xen | 本片 |
|---|---|---|---|---|
| 读-改-写 | 一个 io_req：写方向时 `vie_mmio_read` 读到的是请求里的旧值，不是设备值（缺陷） | `x86_emulate_insn` 经回调先读后写 | `hvmemul_rmw` 先读后写 | 本地设备先读后写；DM 设备拒绝 |
| 状态标志 | 宿主执行 SUB + `pushfq` | 宿主执行同一条指令（`fastop`） | 宿主执行（`_emulate_2op_SrcV`） | SDM 公式，主机测试对照 CPU |
| MOVS 另一侧 | `copy_from_gpa` / `copy_to_gpa`，目的在解码时查 `gva2gpa`（写权限） | 回调读写 guest 内存，完整权限检查 | `hvmemul_rep_movs` 可一次搬多个元素 | 页表查写/用户权限，限 VM 的 RAM 分区，不跨页 |
| REP | 每次退出一个元素，`vcpu_retain_rip` | 可批量 | 可批量 | 每次退出一个元素 |
| 失败 | 注入 #UD / #PF / #GP | 注入异常 | 注入异常 | 停 vCPU（沿用 HV-053 的 `ponytail:`） |

xvisor、bao 只在 ARM 上做 MMIO 模拟（靠 ESR 的 ISV，不解码指令），没有对应实现。

## ACRN C 编码指南例外

| 规则 | 位置 | 原因 |
|---|---|---|
| C-CS-03 / C-CS-04（tab 缩进） | 新代码全部 | 仓库统一 4 空格缩进 |
| C-CU-02（单一 return）、C-ST-06（case 以 break 结束） | `x86_insn_reads`、`x86_insn_writes`、`x86_insn_emulate` 的 `switch` 各 case 直接 return；`x86_insn_movs_ram` 提前返回 | 沿用 HV-053 移植时的写法（同文件既有函数一样），单出口要多一个变量而不更清楚 |
| C-EP-22（魔数） | 操作码字面量（`0x2BU` 等）、AF 的 `0x10U`、页内偏移 `0xFFFU` | 与 ACRN 相同，操作码就是 SDM 的编号，就地注释比起名清楚 |
| C-CU-01（一行一次赋值） | 主机测试里 `e = ..., memcpy(...)` 等 | 只在测试代码 |
| C-LE-01（内联汇编） | 主机测试的 `run_insn`（文件级 `__asm__`，单独成函数，不与 C 混在一个函数里，满足 C-FN-16） | 测试要在 CPU 上执行同样的字节 |

## 不做

- STOS 以外、MOVS 以外的串指令（LODS、SCAS、CMPS、INS / OUTS 的 MMIO 形式），新设备（工单约定）。
- ACRN 表外的操作码（决定 1 的列表）。
- 异常注入：失败仍是停 vCPU。
- DM 设备上的读-改-写（决定 2）。

## 验证

- **主机测试**：
  - `instr_emul_test`：同一串字节在宿主 CPU 上执行（`run_insn`：可执行页里放指令加 RET，装入/取回全部通用寄存器
    与 RFLAGS，内存操作数在 (%rsi)），再经解码器与模拟器跑一遍，比较 16 个寄存器、内存（含越界保护字节）和
    SDM 定义的标志（AND / OR / TEST 不比 AF，BT 只比 CF），未定义以外的 RFLAGS 位必须不变，写给设备的值不得超出
    操作数宽度。覆盖 20 种编码（SUB、两种 CMP、AND、OR ×2、TEST ×2、XCHG ×2、Group 1 的 80 / 81 / 83 各 /1 /4 /7、BT），
    宽度 1 / 2 / 4 / 8，寄存器 CL、AH、BH、DIL（空 REX）、R10，21 个边界值两两组合（0、1、0x7F、0x80、0xFF、
    0x7FFF、0x8000、0x7FFFFFFF、0x80000000、2^63 等），立即数 imm8 / imm16 / imm32 各一组，初始标志全清与全置。
    MOVS 与 STOS：宽度 1–8、64 / 32 位地址（67 前缀，数据页用 `MAP_32BIT` 放在 2 GB 以下）、REP 计数 0–3、DF 两个
    方向、MMIO 在源或在目的，逐元素按 vmexit.c 的方式驱动，与 CPU 一次执行整条 REP 的结果比较。
    另有解码拒绝用例：Group 1 /0 /2 /3 /5 /6、0F BA 非 /4、0F A3、0B、REP OR、32 / 16 位模式的 MOVS、FS / GS 源。
  - `x86_vmexit_test`：64 位模式、四级页表的假 guest：OR 先读后写（两个故障方向）、CMP 只读且写故障不符时停、
    MOVS 两个方向（含 DF）、只读页（CR0.WP）与 RAM 分区外都停且无访问、WP=0 时允许、DM 设备的读-改-写停且不改寄存器；
    第二阶段写保护的目的页：停、RAM 不变、无设备访问；从该页读出写到设备照常；退出检查之后才被保护：设备已读，
    但 RAM、RDI、RIP 都不变。
  - `npt_test` / `ept_test`：`npt_lookup_access` 对写保护叶子拒绝写、允许读，可写的 4 KB 与 2 MB 叶子允许写。
  - `guest_fetch_test`：`x86_gla2gpa` 的 U / RW / WP / 非规范地址。
- **QEMU 门禁**：`make test-x86` 的 mmio 场景（SVM 与 `X86=vmx`），`tests/x86/guest/mmio.S` 新增位 0x01000–0x80000：
  每条指令前把六个状态标志设成相反值，执行后核对标志与结果；CMP / TEST 用设备的 LAST 寄存器确认只有读；
  MOVSQ RAM → 设备、DF 置位的 MOVSL 设备 → RAM、REP MOVSB 设备 → RAM。两个 VM 都跑，期望 `done ... (x1=0x0)`；
  结尾的 ADD（83 /0）仍是“instruction not emulated”的负向判定。
- **变异**（各施加一次、确认失败、还原）：见「结果」。
- **既有门禁**：`make test-x86-linux`、`make test-x86-dm`（SVM 与 VMX）不回归；`make test`、`make test-linux`。

## 结果

关卡② 修复后在 `739f288`（develop `6c8c605` 之上的 test、feat 两个提交）上运行，日志在产物目录 `h330/gate2-fix/`；
修复前的一轮（develop `021125f`，含 `make test` 与 `make test-linux`）在 `h330/`。修复只改 x86 代码，通用代码未动，
因此本轮不重跑 `make test` / `make test-linux`。

| 门禁 | rc | 关键证据 |
|---|---|---|
| `make host-test` | 0 | `instr_emul PASS (61191 assertions)`、`x86_vmexit PASS (59)`、`guest_fetch PASS (31)`、`npt PASS (100)`、`ept PASS (60)` |
| `make`、`make dm`、`make -s dm-x86` | 0 | |
| `make test-x86`（SVM） | 0 | 12 个期望全 PASS；mmio：`SVM HVC: done VM0/VM1 (x1=0x0)`，结尾 ADD 仍 `instruction not emulated` |
| `make test-x86 X86=vmx` | 0 | 12 个期望全 PASS；`VMX HVC: done VM0/VM1 (x1=0x0)` |
| `make test-x86-linux`（SVM / VMX） | 0 / 0 | `x86 Linux PASS (SVM)` / `(VMX)` |
| `make test-x86-dm`（SVM / VMX） | 0 / 0 | `x86 DM PASS` |

变异（在产物目录的副本上各施加一次，三个主机测试至少一个失败，还原后无差异）：SUB 丢 CF、getcc 不算 CF / OF 公式错 /
不算 AF / PF 取反、AND 不写回、AND imm 归为只读、逻辑运算保留旧 CF、CMP 操作数顺序反、0x80 不是字节操作、立即数不按宽度截断、
TEST 字节按整寄存器读（ACRN 的写法）、BT 不取模、XCHG 不写寄存器、MOVS 的 DF 方向反、MOVS 不步进 RSI、MOVS 的 RAM 侧取反、
Group 1 /0 被接受、0F BA /5 被接受、32 位模式 MOVS 被接受、FS 源被接受；vmexit：读-改-写跳过写、先写后读、去掉读-改-写的方向豁免、
去掉方向检查、RFLAGS 不提交、去掉 RAM 分区边界、边界少算 n、MOVS 不查写权限、MOVS 不写 RAM、DM 设备允许读-改-写；
页表遍历：忽略 RW、忽略 WP、忽略 U、去掉规范地址检查。关卡② 修复：`npt_lookup_access` 去掉 W 检查（npt、ept 失败）、
`ram_hpa` 永远按读查（x86_vmexit 失败）、退出时按读查（失败）、写 RAM 时按读查（失败）、读方向误按写查（失败）。
全部被抓住。QEMU 门禁没有做变异（主机测试已覆盖同样的路径）。
