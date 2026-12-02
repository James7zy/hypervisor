# HV-054：x86 Linux 启动协议与 AMD-Core 出口 —— 计划与片 L1 设计

> 日期：2026-12-02。Linear [H-258](https://linear.app/jamestam/issue/H-258)（HV-054，批次 AMD-Core 的出口票）。前置全部完成：HV-042/AMD
> （H-257，`56acc38`）、HV-046/AMD、XL-019、HV-053、HV-050。范围含 2026-12-02 从 H-257 片 B2 移入的 AP 启动与 SMP 验收。
> 风险等级：L1 **R2**（新的 guest 平台描述与启动路径；构建器的输入不可信但每个值有界，见决定 6），L2 **R2**（INIT /
> SIPI 跨 pCPU），L3 待定（复位时若要从 guest 写过的内存重建即升 R3，见决定 6）。

## 目标

hypervisor 在 QEMU TCG（`-cpu qemu64,+svm,+npt`）上静态拉起两个 x86 Linux VM，各两个 vCPU，都进到 busybox shell，控制台经 16550 vUART
多路复用；`make test-x86-linux` 连跑 3 次绿。

## 关键决定（对照 `../linux-6.12.103` 源码，并在 L1 的 QEMU 运行里逐条见证）

1. **平台描述用硬件精简（HW-reduced）ACPI，外加一个描述 COM1 的 DSDT。**
   - **表**：RSDP v2、XSDT、FADT v6、MADT、DSDT。
   - **FADT**：
     - `HW_REDUCED_ACPI`。
     - `IAPC_BOOT_ARCH` = 无 VGA、无 CMOS RTC；8042 与 LEGACY_DEVICES 位留 0。
     - `RESET_REG` = SystemIO 0xCF9 写 6，并置 `RESET_REG_SUP`。这样 Linux 重启先走 0xCF9，L3 只需实现 0xCF9，8042 复位可不做。
   - **MADT**：
     - 每个 vCPU 一个 LAPIC；IOAPIC 在 0xFEC00000，GSI 从 0 起。
     - 一条 ISA 4 → GSI 4 的中断源覆盖（ISO）。
     - flags = 0（无 PCAT_COMPAT）。
   - **为什么精简**：精简模式下 Linux 用空的 legacy PIC，没有 `timer_init`，`setup_IO_APIC` 跳过 `check_timer`。所以不需要 vPIT、vPIC，H-257 片 D 记的 `check_timer` 风险不存在。
   - **代价：Linux 不预分配 legacy IRQ。** 写死在 IRQ 4 上的传统 COM1 口 `request_irq` 会失败，控制台随之打不开。见证：第一次跑到 `Run /init` 后 init 退出，panic。
   - **所以 DSDT 带 `\_SB.COM1`**：`PNP0501`，`_CRS` = IO 0x3F8/8 加 `IRQNoFlags{4}`，与真 PC 一样。AML 用 iasl 生成后嵌进代码，ASL 写在注释里。8250_pnp 经 `acpi_register_gsi(4)` 拿到中断。见证：`00:00: ttyS0 at I/O 0x3f8 (irq = 24)`，`/proc/interrupts` 里 `IO-APIC 4-edge ttyS0` 计数增长。
   - **RSDP**：同时写进 `boot_params.acpi_rsdp_addr`（0x070，协议 2.14），不只靠扫描 0xE0000。
2. **时钟**：
   - guest 看到 TSC-deadline（片 C）。`calibrate_APIC_clock` 第一行就返回。
   - TSC 频率经命令行 `tsc_early_khz=` 给出。`native_calibrate_tsc` 只认 Intel，而 AMD 上没有 PIT 就校准不了。这个值是 hypervisor 启动时测得的，所以命令行与 `boot_params` 在运行时生成。
   - 另加 `tsc=reliable`：没有别的时钟源给 watchdog 比对。
   - CPUID.6 EAX[2] 置位（ARAT）：vLAPIC 定时器在任何 C-state 都不停。不置的话 lapic-deadline 带 C3STOP，又没有广播设备，guest 只能用周期 tick。
   - 不冒充别家 hypervisor 的 CPUID 签名。
3. **启动协议**：
   - **入口**：用 32 位保护模式入口，代替票里写的 64 位入口（记为决定）。HV-052 的 `vcpu_arch_reset` 已按 boot.rst 设好：平坦 CS 0x10 / DS 0x18、分页关、IF=0、`RSI` = `boot_params`。64 位入口要先建页表，没有收益。
   - **GDT**：没有设 GDT。Linux 的 32 位入口在重载段寄存器之前先装自己的 GDT（`ponytail:` 注记在 `vcpu_arch_reset`）。
   - **内核位置**：读 bzImage 的 setup header 后，内核**放在 16 MB**（`pref_address`）。可重定位的 64 位内核在 `max(align_up(装载地址), pref_address)` 处解压，工作区大小是 `init_size`（现镜像约 24 MB）。原计划放 1 MB，按这个公式边界会算错（读 `head_64.S` 与镜像头发现）。
   - **不可重定位的内核**：只接受为 16 MB 构建的。
   - **`code32_start`**：填 16 MB。
4. **布局**（每 VM 256 MB，GPA 0 起，NPT 映射）：

   | GPA | 内容 |
   |---|---|
   | 0x10000 | `boot_params`（整页清零后写；`bootinfo_ipa` = `BOARD_LINUX_DTB_IPA`，在 x86 上就是这一页） |
   | 0x20000 | 命令行（≤ 2048，且 ≤ 内核的 `cmdline_size`） |
   | 0xE0000 | ACPI 表，RSDP 打头，16 字节对齐，在 e820 的保留洞里 |
   | 16 MB | 内核与解压工作区 |
   | 64 MB | QEMU loader 暂存的 bzImage（整个文件） |
   | 128 MB | initramfs 原地使用。给 Linux 的长度是固定的 32 MB 窗口：loader 不传文件长度，而 Linux 的 initramfs 解包会跳过文件后的零 |

   - e820：0–0x9FC00 RAM、0x9FC00–1 MB 保留、1 MB–末尾 RAM。
   - HPA：VM0 在 1 GB，VM1 在 2 GB（`board.h`）。QEMU 用 `-m 3G`：VM1 到 2.25 GB 才结束，pc 机型在 3 GB 以内的 RAM 都在 4 GB 以下，hypervisor 的恒等映射覆盖得到。
5. **镜像**：
   - 构建：`tests/x86/linux/build.sh`，产物放在仓库外的 `~/Music/virtual/x86-linux-gate/`。
   - 内核：`x86_64_defconfig` 加片段 `tests/x86/linux/x86-linux.config`：
     - `PCI=y`，启动时用 `pci=off`。`PCI=n` 时 ACPICA 装不上默认的 PCI 配置空间处理器，整张表加载失败（见证：`AE_BAD_PARAMETER`）。
     - `SERIAL_8250_DETECT_IRQ` 关。IRQ 探测要等 THRE 中断，固定 IRQ 由 PNP 给出。
     - `RANDOMIZE_BASE` 关，模块关。
   - 内核源码：从一份干净拷贝构建。`../linux-6.12.103` 里有 arm64 的树内构建，Kbuild 拒绝 `O=`。
   - busybox：从 `git archive` 出的提交树构建（工作树是 CRLF）。
   - initramfs 可复现：固定时间戳、排序、`gzip -n`。
   - 构建机要有 libelf 头文件（objtool）。
   - 两个镜像的 sha256 与 `make test-x86-linux` 在 L3 一起钉住。
6. **构建器在 `vm_arch_create` 里跑，不在 `vcpu_arch_reset`。**
   - `vm_arch_create` 返回 int，所以镜像缺失或不合格时，该 VM 留 EMPTY，打印 `no Linux to boot (n)`，其他 VM 照常运行。L1 里 VM1 没有镜像，走的就是这条路径。`vcpu_arch_reset` 是 void，没有失败出口。
   - 构建器读的输入**不可信但有界**。启动时读的是 QEMU 放进来的镜像，但 Service VM 经 `hc_vm_destroy` + `hc_vm_create` 重建一个静态槽时，构建器读的是该 VM 上次运行写过的 RAM（gate ② 指出）。所以从镜像读来的每个值都有界：头读取之前先检查头在 RAM 内；setup 长度、`syssize`、`init_size`、`pref_address`（防回绕）、initrd 与 `ncpus` 都有上限。越界写不可能发生，guest 最多弄坏它自己的下一次启动。
   - `vm_reset` 不重建。暂存区在 e820 里是 RAM，guest 运行后可能已经写过，从那里重建就成了信任边界。复位怎么做由 L3 决定。候选是：把镜像暂存在任何 VM 之外的 host 区，每次 create / reset 时拷进 guest。
7. **`vm_config_arch` 保持两个字段**（票里“XL-003 拆分”一项的决定）：
   - 两个 Linux VM 用同一条命令行，vCPU 数也相同。
   - 这两个值以及暂存地址都写成 arch 内的常量，带 `shortcut:` 注记。
   - 识别 Linux VM：静态 VM 且 `bootinfo_ipa` ≠ 0（测试 guest 都是 0）。
   - 有两个 VM 要不同值时，再挪进 `vm_config_arch`。
8. **guest 读到的 MSR 与 CPUID**：
   - CPUID.1 和 0x8000_0001 EDX 隐藏 MCE、MTRR、MCA。MCG MSR 的 #GP 对 Linux 是致命的，panic “MCA architectural violation”；见证：第一次运行。
   - `MSR_K8_INT_PENDING_MSG`（0xC0010055）读 0：family 0xF 的 E400 路径不加保护地读它。
   - 其余未知 MSR 照旧 #GP。Linux 的 `rdmsr` 修复只告警一次。L1 最终的启动日志里没有 `unchecked MSR access`。
9. **16550 的 THR 空（THRE）改成一次性**（`dm/vuart.c`，只在 `CONFIG_VUART_NS16550`）：
   - **置位**：IER.ETBEI 0→1 时；每次写 THR 后（发送是瞬时的）。
   - **清除**：报告它的那次 IIR 读。
   - **中断**：锁存从 0 变 1 且 ETBEI 开着时，线 4 脉冲一次，所以一次突发写只有一个边沿。
   - 这符合 Linux 的 THRE 启动探测：两次 ETBEI 0→1，各读一次 IIR。
   - 原来的电平式 THRE 在 Linux 下发送会停住。见证：只敲一次输入时，回显停在半行；每秒重复输入时，靠接收中断顺带发送，掩盖了这个问题。
10. **`memcpy` 进 `lib/string.c`**：gcc 在 `-ffreestanding` 下仍可能生成 `memcpy` 调用，变长拷贝也要用它，与 `memset` 同理。

## 分片与时间盒

参考 ARM 侧 Linux 到 shell，以及 H-257 的五片（都在同一天完成）。HV-054 总时间盒 **3.5 天**，到期即止。超过 4.5 天（时间盒 + 30%）就在 Linear 写重排。

| 片 | 内容 | 时间盒 |
|---|---|---|
| L1 | 决定 1–10；**一个 VM、一个 vCPU** 跑到 busybox 提示符，敲入一次的命令能完整回显 | 1.5 天 |
| L2 | AP 启动：INIT / SIPI（实模式入口 `向量 << 12`）；AP 的 `vlapic_reset` 带下限；INIT 复位与并发收下互斥；MADT 列出两个 CPU；CPUID 0xB / 0x1F / 0x8000001E 拓扑。验收：`nproc` = 2，跨 vCPU IPI 唤醒 HLT | 1 天 |
| L3 | 两个 VM、焦点切换；guest 复位（0xCF9 → 停 VM + lifeline 事件，或按决定 6 重建；Service VM 的 `vm_reset` 返回 EPERM，要一起定）；`make test-x86-linux`（sha256 前置校验、只敲一次输入、跑 3 次）；报告（TCG 启动时间、真机未验项） | 1 天 |

gate ① 的阻断与主要项（1–5）都是 L1 验收的前提，不按“新缺口记为已知缺口”处理，已全部纳入 L1。L1 用时在时间盒内。

## 片 L1：做了什么

- **`arch/x86/guest/x86_boot.{c,h}`**：纯函数构建器（GoF Builder，与 ARM 的 guest DTB 同一角色）。失败码：
  - -1：不是 bzImage，或这个加载器放不下它；
  - -2：放不下；
  - -3：命令行太长。

  失败时什么都不写。
- **`svm.c`**：
  - `vm_arch_create` 调构建器；
  - CPUID：MCE、MTRR、MCA 隐藏，ARAT；
  - `do_msr` 增加 0xC0010055；
  - GDT 注记。
- **`board.h`**：入口 16 MB；`boot_params` 0x10000。
- **`dm/vuart.c`**：THRE 一次性。
- **`lib/string.c`**：`memcpy`。
- **`run_x86_test.sh`**：`X86_TEST_MEM`。
- **`tests/x86/linux/`**：内核片段与构建脚本。

**没做**：AP（L2）；第二个 VM、焦点、复位、`make test-x86-linux`（L3）；PCI、virtio、ACPI 电源管理；x2APIC（Linux 不会打开）。

**已知代价**：Linux 读 CMOS RTC 时，空端口读回全 1，`mach_get_cmos_time` 在 UIP=1 上空转约 1.7 s（TCG），之后打印 `Unable to read current time from RTC`。L3 量启动时间时再决定要不要让 0x70/0x71 回最小应答。

## 设计模式检查（GoF）

- **Builder**：`x86_boot_build` 一次组装 `boot_params`、e820、命令行和 ACPI 表。它保持纯函数、可自由移植，将来 AMD 的设备模型可以复用，就像 ARM 的 `guest_fdt`。
- **不新增**：VM 配置沿用 `vm_config` / `vm_config_arch`（决定 7）；入口沿用 HV-052 的 32 位复位；COM1 的中断沿用 vUART 已有的 `virq_pulse`。
- **放弃**：构建时生成 `boot_params` 与 ACPI，再交给 loader 装载。原因是 `tsc_early_khz` 在运行时才测得。

## 测试

- **host-test**：
  - `x86_boot_test`（118 个断言）：
    - RAM 先填 0xA5，抓出没写到的地方。
    - 头校验：魔数、协议版本、`LOADED_HIGH`、头长度、可重定位或 16 MB。
    - 工作区：`max(align_up, pref_address)` 与 initrd 不重叠；暂存区不在拷贝之下；内核与头不越过 RAM。
    - 命令行有两个上限。
    - `boot_params` 各字段、`code32_start`、e820 三段，页内其余部分为零。
    - ACPI：RSDP 两个校验和、XSDT、FADT（精简位、无 VGA/CMOS、`RESET_REG`、DSDT 指针），DSDT 里的 COM1 AML，MADT 的 1 个 / 2 个 LAPIC、IOAPIC、ISO，以及所有校验和。
    - 每种拒绝都不写任何东西。
    - gate ② 补的：头长度以外的暂存字节不进 `boot_params`；initrd 在内核下方可接受；`pref_address` 接近 2^64 时拒绝；`ncpus` 为 0 或超过 23 时拒绝；拷贝尾落在暂存 setup 区时头仍正确。
  - `vuart16550_test`：THRE 一次性。包括 ETBEI 的边沿、IIR 读清除、突发写只有一个边沿、ETBEI 关时只锁存，以及接收数据在 IIR 里优先时 THRE 仍保持锁存。
  - `string_test`：`memcpy`。
- **QEMU（L1 见证）**：一个 VM 一个 vCPU，`-m 3G`，loader 把 bzImage 放在 HPA 0x44000000，initramfs 放在 0x48000000。60 s 内完成启动：
  - `x86 guest up: 1 cpu`、提示符；
  - 只敲一次的 `cat /proc/interrupts; echo done-$((40+2))` 完整回显；
  - `ttyS0` IRQ 24 计数增长，`LOC` 增长；
  - 没有 `unchecked MSR`、`ACPI Error` 或 panic。

  可复现命令写在 L3 的 gate 里。
- **回归**：`make test`、`test-linux` ×3、`test-x86`、`host-test`、`check-arch-boundary`、`test-x86-stub`（结果见文末）。

## 文档影响

- `arch-hook-contract.md`：`vm_arch_create` 的 AMD 列（Linux VM 的引导构建与失败语义）。
- `architecture-x86.md`：guest 平台描述。
- 根 Makefile 里 `test-x86-stub` 的注释：Linux 档不再是占位。
- ADR 候选“x86 guest 的平台描述”（精简 ACPI 加 COM1 DSDT，ARM 的对应物是 ADR-0039）：等 L3 定下复位方式后一并写；AMD 的设备模型会面对同一个选择。

## gate ① 评审（独立子代理，2026-12-02）

结论：**有条件通过**。共 2 个阻断、3 个主要、7 个次要和若干 nit。处置：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 阻断 | 精简 ACPI + 空 DSDT → ttyS0 没有可用 IRQ | 采纳 (a)：COM1 写进 DSDT（决定 1），已见证 |
| 2 | 阻断 | vUART 不发 THRE 中断，发送停住 | 采纳：THRE 一次性（决定 9），已见证 |
| 3 | 主要 | MCE 初始化 panic | 采纳：CPUID 隐藏 MCE、MTRR、MCA（决定 8）。不采纳“每个未知 MSR 都打印”：guest 可借此刷 hypervisor 控制台 |
| 4 | 主要 | 复位时无法重建；构建器失败无出口 | 采纳 (b)：放进 `vm_arch_create`（决定 6）；复位交给 L3 |
| 5 | 主要 | 输入与布局没写清 | 采纳：布局表（决定 4），`acpi_rsdp_addr`，`vm_config_arch` 的决定（决定 7） |
| 6 | 次要 | 构建步骤按原文跑不通 | 采纳：干净拷贝与 `git archive`（决定 5） |
| 7 | 次要 | FADT / MADT 字段 | 采纳 `RESET_REG` 与 `IAPC_BOOT_ARCH`；RTC 空转记为已知代价 |
| 8 | 次要 | 64 位入口的偏离；GDT | 采纳：记为决定 3，加 `ponytail:` 注记 |
| 9 | 次要 | ARAT | 采纳 |
| 10 | 次要 | 时间盒与范围锁 | 采纳：1–5 纳入 L1 |
| 11 | 次要 | 测试计划 | 采纳（0xA5 预填、头长度、`RESET_REG`、AML 字节）；QEMU 期望文件随 L3 的 gate |
| 12 | 次要 | 缺文档影响一节 | 采纳（上一节） |
| 13 | nit | `-m 3G` 多余；`pci=off`；`nokaslr`；宏名 | 不采纳 `-m 3G` 一条：VM1 在 2 GB 起，到 2.25 GB 结束。`pci=off` 保留（`PCI=y`）。KASLR 在片段里关掉。宏名加注释，不改名 |

## L1 gate 结果（合入前，工作树）

- `make test`：rc=0，唯一的 FAIL 行是预期的 pause-fault 那条。
- `make test-linux`：3 / 3。
- `make test-x86`：7 / 7（MCE / MTRR / MCA 隐藏与 ARAT 不影响测试 guest）。
- `host-test`：通过，`x86_boot` 71、`vuart16550` 261、`vuart` 178、`host_test` 285 个断言（gate ② 之前；之后的数字见下）。
- `check-arch-boundary`、`test-x86-stub`：通过。

## gate ② 评审（独立子代理，2026-12-02）

结论：**有条件通过**。0 个主要、6 个次要、5 个 nit。处置：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 次要 | 载荷尾落在暂存的 setup 区时，内核拷贝先覆盖了头，`boot_params` 拿到垃圾（已证实） | 采纳：先清零 `boot_params` 并拷头，再拷内核；加用例 |
| 2 | 次要 | `pref_address` 接近 2^64 时 `end` 回绕，跳过检查（已证实，写仍在 RAM 内） | 采纳：`start ≥ ram_size` 或 `init` 超过剩余即 -2；加用例 |
| 3 | 次要 | 决定 6 说输入不可由 guest 控制，不对（destroy 后 create 会重建） | 采纳：改写决定 6；`svm.c` 加 `shortcut:` 注记 |
| 4 | 次要 | `ncpus` 无上限，超过 23 个会溢进 DSDT | 采纳：`X86_BOOT_MAX_CPUS` = 23，0 或超出即 -2 |
| 5 | 次要 | 测试漏的变异：头拷贝长度、initrd 在内核下方、1 / 2 两条、RX 优先于 THRE | 采纳：全部补上，并用 4 个变异体复核，都被抓到 |
| 6 | 次要 | 过时注释：`svm.c` 的 volatile、配置片段、`build.sh` | 采纳：guest 取指改用 `memcpy`，两处注释改正 |
| 7a | nit | c1 的领域应为 `base_libs` | 采纳 |
| 7b | nit | 没有镜像的 VM1 打印 `BUG: … arch init failed` | 不采纳：那行在通用的 `vm.c`，不在本片范围；L3 加入第二个 VM 的镜像后，这行不再出现 |
| 7c | nit | 错误码 -4 没写进文档 | 采纳：写进头文件注释 |
| 7d | nit | 32 MB initrd 窗口没有 `shortcut:` 注记 | 采纳 |
| 7e | nit | 命令行余量只够 16 位数字 | 采纳：余量改为 36 |

修完后：`x86_boot` 118、`vuart16550` 270 个断言。
