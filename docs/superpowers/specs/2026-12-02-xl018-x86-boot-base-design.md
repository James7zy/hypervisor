# XL-018：x86 构建与启动基座 —— 设计

> 日期：2026-12-02。Linear [H-250](https://linear.app/jamestam/issue/H-250)（批次 AMD-Core 第一张）。
> 前置证据：[HV-048 报告](../../reports/2026-12-02-hv048-svm-spike.md)（Multiboot + 长模式 + TCG 的做法已在 spike 跑通）。

## 目标

`ARCH=x86` 从“只链接不运行”的 stub 变成能在 QEMU 上启动的 hypervisor：Multiboot 入口进长模式，16550 打印横幅，
IDT 接住异常并报出来；`make test-x86` 跑第一个 x86 场景。SMP / ACPI / LAPIC（XL-019）、SVM（HV-052）不在本票。

## 设计

```mermaid
sequenceDiagram
    participant Q as QEMU（-kernel，Multiboot 1）
    participant H as arch/x86/common/head.S
    participant M as boot/main.c（通用）
    participant C as arch/x86/common/cpu.c
    Q->>H: 32 位保护模式，EBX = Multiboot 信息
    H->>H: 自带 GDT（64 位 CS）、栈；4 GB 恒等映射（2 MB 页）；PAE、EFER.LME、PG
    H->>M: hypervisor_main(mbi)
    M->>M: uart_init(0x3F8)（16550，端口 I/O）→ 横幅
    M->>C: cpu_arch_init()
    C->>C: 建 IDT（向量 0–31 → entry.S → x86_exception）
    C->>C: #UD 自检：ud2 → 处理函数认出自检、RIP += 2、IRETQ
    C-->>M: 打印 "x86: #UD self-test ok"
    M->>M: vm_init / vm_run（其余钩子仍是 stub）
```

1. **板子**：新 board `qemu_pc` **取代** `board/stub`（Kconfig `BOARD_QEMU_PC`，`qemu_pc_defconfig` 取代
   `stub_defconfig`）。`test-x86-stub` 保留名字，改为构建 `qemu_pc`——“缺钩子即链接失败”的检查不丢，
   因为 `stub/hooks.c` 仍提供所有还没实现的钩子。`board.h` 的 `BOARD_*` 宏沿用 stub 的占位值
   （x86 的 VM 配置由 HV-054 定）。
2. **`arch/x86/common/`**（ADR-0032 的目录约定）：
   - `head.S`：Multiboot 1 头（不设 bit 2）、32 位入口、恒等映射前 4 GB（覆盖 XL-019 要用的 LAPIC /
     IOAPIC MMIO）、自带 GDT 与 16 KB 启动栈、进长模式、`hypervisor_main(ebx)`。
   - `entry.S`：异常向量 0–31 的入口桩，统一压“向量号 + 错误码（无则 0）+ 通用寄存器”，调
     `x86_exception(frame)`，返回时 `iretq`。
   - `cpu.c`：IDT、`cpu_arch_init`、`cpu_arch_halt`、`x86_exception`（自检以外的异常打印向量、错误码、RIP、
     CR2 后停 pCPU）。
   - `uart_16550.c`：`uart.h` 接口的 16550 实现（`uart_init/putc/getc/rx_irq_enable`），端口 I/O。
     放在 `arch/x86/` 而不是 `drivers/`：`inb/outb` 是 ISA 语义（ADR-0015 边界）。
3. **链接与装载**：64 位 ELF 链接到 1 MB；`make test-x86` 用 `objcopy -O elf32-i386` 转成 QEMU 的
   Multiboot 装载器收的格式（HV-048 已证）。
4. **`stub/hooks.c`**：删去 `cpu_arch_init` / `cpu_arch_halt`（移到 `common/cpu.c`），文件头注释改为
   “x86 上还没实现的钩子”；以后每张 AMD 票从这里搬走自己实现的钩子，空了就删文件。
5. **`make test-x86`**：`tests/run_x86_test.sh` 起 QEMU（`-accel tcg -cpu qemu64,+svm,+npt -m 2G -nodefaults
   -no-reboot -serial stdio`，超时 30 s），按 `tests/x86/expect/boot.txt` 逐行 `grep -F` 检查，且输出里不得出现
   `EXCEPTION`。不进 `make test`（ADR-0032 决策 7）。
6. **`X86=svm` 不在本票引入**：现在没有 `arch/x86/svm/` 代码，引入选择变量只是“以后用”。由 HV-052 在第一份
   SVM 代码落地时引入——这是对票面“做”第一条的范围调整，记在这里。

### 模块关系

```mermaid
flowchart LR
    HEAD["common/head.S<br/>Multiboot、清 .bss、页表、GDT"] -->|"hypervisor_main(mbi)"| MAIN["boot/main.c（通用）"]
    MAIN -->|uart_init / putc| UART["common/uart_16550.c"]
    MAIN -->|cpu_arch_init / halt| CPU["common/cpu.c<br/>屏蔽 8259、IDT、#UD 自检"]
    CPU --> ENTRY["common/entry.S<br/>向量 0–31 → x86_exception"]
    MAIN -->|其余 *_arch_* 钩子| STUB["stub/hooks.c（尚未实现）"]
    BOARD["board/qemu_pc<br/>board.h board.mk linker.lds"] -.-> HEAD
```

## 关卡①修订（2026-12-02，approve with changes，0 blocker / 2 major / 6 minor；以本节为准）

1. （major）`head.S` 自己清 `.bss`（`__bss_start` / `__bss_end` 由 `linker.lds` 给出，`rep stosl`，保留 EBX），
   不依赖装载器：页表与通用层的全部静态变量都在 `.bss`。
2. （major）同步改掉“x86 只是 stub / 不能运行”的旧说法：`scripts/build.sh`（默认板子 `stub` → `qemu_pc`，帮助文字）、
   `hypervisor/Kconfig`、`README.md`、ADR-0015 状态头加 2026-12-02 注记、`current-architecture.md`。
   `REVIEW.md`（“当前 x86 stub 只验证链接”）与 `CLAUDE.md`（“Only ARM64 runs today”）是规则文档，按 REVIEW.md 须用户同意，
   **本票不改，在报告里提给用户**。
3. （minor）`cpu_arch_init` 先屏蔽两片 8259（`0x21` / `0xA1` 写 `0xFF`）：BIOS 把它们放在 0x08–0x0F，开中断后会冒充 #DF..#PF。
4. （minor）`boot.txt` 加 `[hv] pCPU3 power-on failed (-1)`，证明通用的 `vm_init` / `vm_run` 跑到了；超时默认 10 s
   （`X86_TEST_SECS` 可调），上文“30 s”作废。`board-nr-cpus` 必须保持 4：`vm_configs.c` 把 vCPU 放在 pCPU2/3，
   改小会让 `vm_init` 走 BUG 停机。
5. （minor）帧契约：带错误码的向量是 8、10–14、17、21、29、30，其余由入口桩压 0；15 个 GPR + 向量 + 错误码 + CPU 压的 5 个字 =
   22 × 8 = 176 字节，保持调用时 16 字节对齐。`cpu.c` 用 `_Static_assert` 固定。
6. （minor）已知限制补充：`boot_stack` 紧挨在页表上方，栈溢出会先写坏恒等映射，再谈 #DF——同属“无 TSS / IST”的限制。
7. （minor）`test-x86` 与 `test-x86-stub` 都用 `$(X86_CROSS_COMPILE)`。
8. （minor）补模块关系图（见上）。

## 设计模式检查（GoF）

- UART 后端沿用现有的编译期 **Bridge**（`uart.h` 接口 + board 选驱动），16550 只是另一个实现，不加抽象。
- 异常入口是一个统一处理函数，不做按向量的处理表：本票只有“自检”和“报错停机”两种处理，表是多余的间接层。
  XL-019 / HV-052 需要 IRQ 向量时再按 ACRN 的 `dispatch_interrupt` 形状加。
- 放弃：运行期 ops 表（ADR-0032 已否决）。

## 已知限制

- `ponytail:` 不建 TSS / IST：hypervisor 只在 ring 0、只有一个栈。栈坏时的 #DF 会变成三重故障（`-no-reboot`
  下 QEMU 直接退出，测试判失败）；栈溢出还会先写坏紧挨着的页表（关卡①修订 6）。XL-019 起次核、HV-052 进 guest 前需要 TSS（VMRUN 不要求，但 NMI / #MC 需要
  IST）时再加。
- 4 GB 恒等映射用 2 MB 页、全部可写可执行；W^X 归 HV-038。
- 通过的启动日志里有三行 `[hv] BUG: vuart: VMn line 4 not claimable` 和三行 `pCPUn power-on failed`：来自 stub 钩子与占位的
  IRQ 4（没有 x86 VM 布局，HV-054 定），不是回归。stub 的认领可用后，runner 再把 `BUG:` 加进拒绝模式。
- 异常入口只有 #UD（向量 6）被自检走到；其余向量的错误码声明靠代码审查，XL-019 / HV-052 有了 #PF 等路径后补实测。
- 没检查 Multiboot 魔数（EAX = 0x2BADB002）：现在没人读 Multiboot 信息，XL-019 开始读时补上。

## 关卡②（2026-12-02，approve with changes，R2；1 major / 3 minor / 2 nit，全部处理）

1. （major）runner 在没有 expect 文件或文件为空时假通过 → 要求镜像存在、expect 文件非空。
2. （minor）“4 GB 恒等映射”只是印出来的字（只映射 1 GB 的变异照样通过）→ 启动时读 LAPIC 版本寄存器（`0xFEE00030`），
   映射不够就 #PF，测试判失败。
3. （minor）Makefile 两处旧注释（“link-check stub”“never run”）→ 已改。
4. （minor）日志里的 `BUG:` 行 → 记入已知限制（上节）。
5. （nit）GDT 描述符预置 accessed 位，避免以后 `.rodata` 只读时 CPU 写它出 #PF。
6. （nit）Multiboot 魔数 → 记入已知限制，XL-019 补。


## 验收

- `make test-x86` 绿：横幅、`x86: long mode`、`x86: #UD self-test ok`，无 `EXCEPTION`。
- 变异：自检处理分支去掉 RIP 前进 → 测试失败（死循环在 ud2 或报 EXCEPTION）。
- `make test`（ARM）、`check-arch-boundary`、`make host-test` 不变绿。
