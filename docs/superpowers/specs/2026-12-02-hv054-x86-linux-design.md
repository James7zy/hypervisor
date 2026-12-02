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
     - `RESET_REG` = SystemIO 0xCF9 写 6，并置 `RESET_REG_SUP`。L3 只需实现 0xCF9，8042 复位可不做。（更正，L3 gate ①：Linux 只有在命令行带 `reboot=acpi` 时才先走它，见 L3 决定 1。）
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
   - initramfs 的打包是确定的：固定时间戳、排序、`gzip -n`。但内核和 busybox 都嵌入了构建时间、用户和主机名，所以重新构建会改变两个哈希，要重新钉 `tests/x86-linux-gate.sha256`（L3 gate ② 更正）。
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

  这些检查已写进 L3 的 gate（`make test-x86-linux`）。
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

## 片 L2 设计：AP 启动（INIT / SIPI）与 guest 拓扑

> 2026-12-02。风险 R2（跨 pCPU 写另一个 vCPU 的 VMCB、发布状态并 kick）。时间盒 1 天。

**做**

1. **SIPI**（ICR 投递模式 6）：
   - **目标**：按 vCPU 下标匹配——物理目的地 = 下标，或简写“除自己外全部”/“全部”。不能用目标 vLAPIC 的 ID 寄存器：从没启动过的 AP 的 vLAPIC 还没复位，ID 是 0。纯函数 `vlapic_startup_hits`，放在 `vlapic.c`，有 host-test。
   - **目标**里，物理广播 0xFF（x2APIC 下 0xFFFFFFFF）也算命中。Linux 发 INIT / SIPI 只用物理目的地，所以逻辑目的地不需要支持。
   - **目标不能与兄弟 vCPU 钉在同一 pCPU 上**（gate ② 指出）：一个 VM 的 vCPU 共用 ASID，`vcpu_arch_resume` 不刷 TLB，同一 pCPU 上切换会让一个 vCPU 用到另一个的翻译。今天所有 x86 配置都是 `{0, 1}`；有共享时拒绝 SIPI 并打印原因。
   - **目标必须是 OFF**（等待 SIPI 状态），而且不是 vCPU0。否则忽略。Linux 每个 AP 发两次 SIPI，第二次就落在这条路径上。不接受 vCPU0 是因为 `vcpu_arch_reset` 会连带复位 VM 的 vIOAPIC；停下的 BSP 只能随整个 VM 复位（`shortcut:` 注记）。
   - **启动过程**与 ARM 的 PSCI `CPU_ON` 同形：
     1. `vcpu_arch_reset`，带 vLAPIC 复位与 500 µs 周期下限；
     2. 改写成实模式：CS 选择子 = 向量 << 8、基址 = 向量 << 12、属性 0x009B（**不带 D 位**——QEMU 的 SVM 在 CR0.PE = 0 时也按 D 位决定 32 位代码，留着 `vcpu_arch_reset` 的 0x0C9B 会让跳板的 `ljmpw` 按 32 位解码）；ES、SS、DS、FS、GS 选择子 0、基址 0、属性 0x0093；所有段界限 0xFFFF；IP = 0；CR0 = 0x10（只有 ET，开着缓存；架构上的 INIT 值 0x6000_0010 会关缓存）；IDTR / GDTR 界限 0xFFFF；RSI 清零；只有 vCPU0 打印 `launching … entry=`，AP 打印 SIPI 那一行；
     3. `launched = false`；
     4. 发布 `VCPU_EV_CPU_ON`，`sched_enqueue`，kick 目标所在的 pCPU。
2. **INIT**（模式 5，置位或撤销）：对 OFF 的 vCPU 什么都不做——它已经在等 SIPI。发给运行中 vCPU 的 INIT 也忽略，并带 `shortcut:` 注记：真正的复位要从别的 pCPU 停下它；需要 CPU 热插拔重新上线时再做。
   - Linux 启动 AP 时按序发 INIT 置位、INIT 撤销、两次 SIPI，都用物理目的地，目标都是 OFF，所以这个决定对它是对的。
   - L3 的重启也不受影响：`stop_other_cpus` 用固定向量的 REBOOT IPI 让 AP 停在 `cli; hlt`，NMI 回退被丢弃，然后经 0xCF9（需要 `reboot=acpi`，L3 决定 1）和 `vm_reset` 复位。
   - CPU 下线后再上线（以及 kexec）会失败：约 10 s 后 Linux 报 CPU 没有上线，不会挂死。
3. **“INIT 复位与并发收下”的互斥**：复位只发生在 SIPI 路径上，此时目标是 OFF。`deliver_ipi` 跳过 OFF 的目标；复位先于状态发布完成。读到 ON_PENDING 的发送者，收进的是已复位、软件禁用的 vLAPIC，中断被丢弃。不变式：模式 5 / 6 只来自 ICR（`vioapic_raise` 丢弃模式 > 1），`deliver_ipi` 对 `src` 为空另做检查。
   - 剩下的窗口：发送者看到 AP 正在运行，随后 AP 停下（OFF），而 SIPI 复位它时那个发送者还在收下。今天这不会发生。AP 只会自己在 pCPU1 上停下，或经 `vm_reset`（要求 VM 已暂停且静默）。各个发送者也都已串行：
     - BSP 的 ICR：就是发 SIPI 的那次退出本身；
     - vUART 的 THR 脉冲：在写它的 vCPU 自己的 pCPU 上；
     - 控制台 RX；
     - AP 自己的 EOI：在它停下之前；
     - `lapic_timer_fire`：持 `lt->lock`，复位也持它。
   - 即使发生，损害也只在该 guest 内。并发的两个 SIPI 需要 ≥ 3 个 vCPU，而 `VCPUS_PER_VM` = 2 时唯一的发送者是兄弟 vCPU，自然串行（`shortcut:` 注记）。
4. **guest 自己的拓扑**：一个封装、`VCPUS_PER_VM` 个核、无 SMT。
   - CPUID.1：EBX[23:16] = vCPU 数，EDX.HTT 置位。
   - leaf 0xB 与 0x1F：子叶 0 是 SMT（移位 0、1 个），子叶 1 是核（移位 = order(vCPU 数)），更高子叶无效；EDX = APIC ID。
   - 0x8000_0008 ECX：NC = vCPU 数 − 1。
   - 隐藏 TOPOEXT（0x8000_0001 ECX[22]），让 Linux 不读 0x8000_001E。在有它的真机上，那个 leaf 会露出 host 的拓扑。
   - 同时隐藏 NodeId（ECX[19]）：没有 TOPOEXT 时，Linux 会不加保护地读 0xC001100C。
   - 0x8000_0026 清零：扩展叶上限 ≥ 它的真机上，Linux 会优先用它。
   - 在 TCG 的 `qemu64` 上（基本叶上限 0xD，扩展叶上限 0x8000_000A），Linux 只读 leaf 0xB。0x1F、0x8000_001E 和 0x8000_0026 都不存在。后面这几条是为真机准备的。
5. **MADT 列出 `VCPUS_PER_VM` 个 LAPIC**：`svm.c` 里那条 `shortcut:` 的 vCPU 数一项随之去掉。

**不做**：INIT 复位运行中的 vCPU（CPU 热插拔）；x2APIC 下的 SIPI 已经在同一条路径上（ICR 解码相同），不单独测。

**验收**（QEMU，一个 VM）：
- `smp: Brought up 1 node, 2 CPUs`，`nproc` = 2。
- `/proc/interrupts` 里两个 CPU 的 LOC 都在增长。
- 跨 vCPU 的固定 IPI 能唤醒 HLT 中的 vCPU。只看到“计数增长、命令完成”还不够：IPI 唤醒丢了的话，AP 自己的 hrtimer 迟早也会叫醒它，命令只是变慢（gate ① 主要项）。所以验收是：
  - 连续 50 次 `busybox taskset -c 1 true`；
  - CPU1 的 RES 至少增长 50；
  - 整个循环有墙钟上限。

  这是 H-257 片 B2 远端投递与唤醒顺序的第一次真正运行。Linux 6.12 x86_64 只有 physflat：固定 IPI 是物理目的地，所有 CPU 上线后再加“除自己外全部”简写，所以 B2 的逻辑目的地匹配 Linux 仍然用不到。
- 日志里必须有 `smp: Brought up 1 node, 2 CPUs` 和 `x86 guest up: 2 cpu`；不得出现 `FW_BUG`、`APIC ID mismatch`、`Topology domain`、`failed to report alive`、`unchecked MSR`。
- host-test：`vlapic_startup_hits`。
- 回归：`make test`、`test-linux` ×3、`test-x86`。

### L2 gate ① 评审（独立子代理，2026-12-02）

结论：**有条件通过**。0 个阻断、1 个主要、5 个次要、2 个 nit。全部采纳，已写进上面的设计：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 主要 | 验收证明不了唤醒：唤醒丢了 hrtimer 也会叫醒 AP；`taskset` 没有链接 | 改成 50 次 `busybox taskset`，要求 RES 增长 ≥ 50，循环有墙钟上限 |
| 2 | 次要 | 实模式段属性没写，D 位会让跳板按 32 位解码 | 写进设计（代码本来就是 0x009B / 0x0093） |
| 3 | 次要 | SIPI 调用完整的 `vcpu_arch_reset`：发给 vCPU0 会复位 vIOAPIC；AP 会打出错误的 entry | 拒绝发给 vCPU0 的 SIPI；`launching` 那行只给 vCPU0 打 |
| 4 | 次要 | “不需要新锁”的论证要列全发送者，并写明不变式；`src` 可能为空 | 列全；加 `src != NULL` 检查；更新 `deliver_ipi` 的注释 |
| 5 | 次要 | 拓扑在真机上有两处泄漏：NodeId 的 MSR、0x8000_0026 | 隐藏 NodeId，0x8000_0026 清零 |
| 6 | 次要 | INIT 空操作的边界要写下来 | 写入决定 2（Linux 启动、L3 重启、CPU 热插拔） |
| 7、8 | nit | 物理广播；需要出现与不得出现的日志行 | 写入设计与验收 |

### L2 结果

- **QEMU**（一个 VM、两个 vCPU，gate ① 修改后重建）：
  - 第一次启动就有 `[hv] SVM: VM0 SIPI vCPU1 at 0x99000`、`smp: Brought up 1 node, 2 CPUs`、`x86 guest up: 2 cpu`。
  - `CPU topo: Num. cores per package: 2`。
  - 50 次 `busybox taskset -c 1 busybox true`：CPU1 的 RES 从 15 增到 67（+52 ≥ 50），整个循环约 1 s。
  - 不得出现的日志行：0 处。
- **gate**（gate ① 修改前的工作树；修改只涉及 x86 代码，`test-x86-stub` 与上面的 QEMU 运行之后重跑过）：
  - `make test`：rc=0，唯一的 FAIL 行是预期的 pause-fault 那条。
  - `make test-linux`：3 / 3。
  - `make test-x86`：7 / 7。
  - `host-test`：`vlapic` 199 个断言。
  - `check-arch-boundary`、`test-x86-stub`：通过。

### L2 gate ② 评审（独立子代理，2026-12-02）

结论：**有条件通过**。0 个主要、3 个次要、5 个 nit。全部采纳：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 次要 | 一个 VM 的 vCPU 共用 ASID，只有不在同一 pCPU 上才安全；没有记录也没有检查 | `start_ap` 拒绝与兄弟 vCPU 同 pCPU 的 AP；ASID 注释补上这一条 |
| 2 | 次要 | gate 证据早于 gate ① 的代码修改 | 合入前在最终提交上重跑 `host-test`、`test-x86`（见合入记录） |
| 3 | 次要 | AP 启动还没有可重复的 gate | 记为 L3 要求（下面） |
| 4 | nit | 子叶 ≥ 2 的 ECX 回显了整个输入 | 改为 `sub & 0xFF` |
| 5 | nit | `start_ap` 的注释说得过满 | 改为“看到 OFF 的发送者”，并指向本 spec |
| 6 | nit | CR0 = 0x10 的理由写错了 | 更正：为了开着缓存 |
| 7 | nit | `architecture-x86.md` 里 B2 那句已过时 | 改为指向 L2 |
| 8 | nit | 没有逻辑广播的用例；循环条件难读 | 补用例（`vlapic` 200 个断言）；改写循环 |

**给 L3 的要求**：`make test-x86-linux` 的期望文件：
- 必须有 `smp: Brought up 1 node, 2 CPUs`、`x86 guest up: 2 cpu` 和 `[hv] SVM: VM0 SIPI vCPU1 at`（VM1 同理）；
- 不得有 `FW_BUG`、`APIC ID mismatch`、`failed to report alive`、`unchecked MSR`；
- 包括 50 次钉核运行与 RES 增长检查。

## 片 L3 设计：两个 VM、复位与 `make test-x86-linux`

范围（锁定）：
- 第二个 Linux VM 的镜像；
- 让 guest 可区分 VM 的命令行记号；
- guest 复位（0xCF9）；
- 自动 gate `make test-x86-linux`；
- 收尾报告。

不在范围：从镜像重建 VM（重新启动）；关机（HW-reduced 下没有 `\_S5`）；RTC；PCI。

### 关键决定

1. **复位 = 停下整个 VM + lifeline 事件，不重建**。这与 arm64 的 PSCI `SYSTEM_RESET` 相同：之后由 Service VM 决定怎么办。
   - 0xCF9 上一次带 bit 2（RST_CPU）的写，停下这个 VM 的所有 vCPU，并投递 `VM_LIFELINE_GUEST_RESET`。
   - 读回 0；不带 bit 2 的写丢弃。
   - **命令行加 `reboot=acpi`**（gate ① 阻断项）。原因如下：
     - FADT 带 HW_REDUCED 时，`efi_reboot_required()` 为真。不带 `reboot=` 的话，`reboot_init` 会把默认的 BOOT_ACPI 换成 BOOT_EFI。
     - 我们不经 EFI 启动，所以 `efi_reboot` 直接返回，接着走 BOOT_BIOS：先进实模式，再跳到 0xF000:0xFFF0，而那里是空的 guest RAM。0xCF9 永远写不到。
     - 加上 `reboot=acpi` 后，路径是 `acpi_reboot` → `outb(6, 0xCF9)`。之前只有 0xCF9 自己会响应：8250 关闭、vIOAPIC 清空、REBOOT IPI、vLAPIC 关闭、写 0x472。
     - 这是平台约定的一部分，写进 ADR：非 EFI、HW-reduced 的 guest 需要它。
   - 所以只需要这一个端口；8042 和三重故障不做。三重故障仍是 SHUTDOWN 退出，只停下那个 vCPU。
   - 不重建，所以不跨越决定 6 的信任边界，风险保持 R2。重新启动 Linux VM 要么由设备模型重新拷入镜像（AMD-DM），要么把镜像暂存在任何 VM 之外的 host 区；在那之前，x86 上一个 Linux VM 停下后就一直停着。`vm_reset` 今天在 x86 上只有测试 guest 的生命周期超级调用会用到，Linux VM 没有 HSM，碰不到它。这一点写成 `shortcut:` 注记。
   - Service VM（VM0）自己复位时也一样：它停下，事件没有人读。这与 arm64 相同。
2. **停 VM 的那段循环提到通用代码**（GoF：两个架构共用的一个操作；不是新模式，只是把 arm64 `psci_system_off_vm` 里与架构无关的部分搬进 `vm_lifecycle.c`）。新函数是 `vm_guest_stop(m, event)`：
   - 对每个 vCPU 调 `vcpu_state_stop`；
   - 只 kick 在**别的** pCPU 上 RUNNING 的兄弟 vCPU（注释说明为什么不 kick 停在 EL2 的 pCPU，随代码一起搬）；
   - 最后 `vm_lifeline_post`。
   - arm64 保留打印和 `hv_restore`。`cpu_arch_kick` 在 arm64 上已经先做 `dsb ish`，原来那条显式的屏障随之删掉。
   - x86 在退出处理里调用：当前 vCPU 变成 OFF，`vcpu_arch_run` 返回后 `sched_loop` 看到 OFF 就去挑下一个。
3. **`hv.vm=N` 记号**：`x86_boot_cfg` 加 `vm_id`，构建器在 `tsc_early_khz=` 之后追加 ` hv.vm=N`；命令行余量从 36 加到 53。它和 arm64 的 DTB bootargs 里那个记号一样，gate 用它确认焦点切到了对的 VM。命令行仍是一个常量。
4. **镜像暂存**：VM1 的镜像由 QEMU 的 loader 放在 HPA 0x8400_0000 / 0x8800_0000（VM1 的 `ram_pa` 加上同样的 GPA）。hypervisor 不需要改。
5. **gate**：`make test-x86-linux`。不进 `make test`：它要镜像，而新检出的树里没有。和 `test-linux` 一样是切片关卡与 AMD-Core 出口的固定项。
   - **前置**：`tests/x86-linux-gate.sha256` 两行（bzImage、initramfs）。镜像不存在或哈希不符就报错，指向 `tests/x86/linux/build.sh`。
   - **构建**：`test-x86-stub`（默认的 Linux profile）加 objcopy。
   - **驱动**：`tests/run_x86_linux_test.py` 复用 `run_linux_xvm_test.py` 的 `Qemu` 类（给构造函数加可选的 argv / env，arm64 的调用不变），命令的令牌协议也来自它。`topology` 是 x86 自己的一份，因为 VM1 在 pCPU2/3。x86 上 VM2 同样是晚启动、两个 vCPU 都 OFF，`vm_list` 的格式也是同一份通用 shell。
   - **步骤**：
     1. `vm_list` 拓扑。
     2. 对 VM0、VM1 各做一遍：
        - 切焦点；
        - `cat /proc/cmdline` 含 `hv.vm=N`；
        - `cpu/online` 为 `0-1`；
        - dmesg 里有 `smp: Brought up 1 node, 2 CPUs`；
        - dmesg 里没有 `FW_BUG`、`APIC ID mismatch`、`failed to report alive`、`unchecked MSR`；
        - 50 次 `taskset -c 1 true`，CPU1 的 RES 增长 ≥ 45，循环 ≤ 10 s（阈值的理由见 gate ① 的 m4）。
     3. 记录里必须有 `[hv] SVM: VMn SIPI vCPU1 at`。
     4. 焦点切到 VM1，`busybox reboot -f`，等 `[hv] SVM: VM1 reset`。`vm_list` 显示 VM1 halted，VM0 仍然 on。焦点回到 VM0，命令仍然有回应。
     5. 打印每个 VM 的启动时间（报告用）：取 dmesg 里 `Run /init` 的时间戳，即该 VM 自己的时钟。
   - 输入只敲一次：沿用 4 字节一块、3 ms 间隔的发送；启动期间的重试只发换行。
   - 跑 3 次。
6. **RTC 空转**：本片不处理。空端口读回全 1，UIP 总是 1，`mc146818_get_time` 每 100 µs 重试，直到 1000 ms 的 guest 时间用完。所以它是约 1 s 的固定代价，由时间决定，与 TCG 和 CPU 速度无关，真机上也一样（启动到 `/init` 约 3 s，guest 时间）。让 0x70 / 0x71 回最小应答是一个新设备，记为已知缺口，不追加进本片。
7. **ADR**：写“x86 guest 的平台描述”。内容是 HW-reduced ACPI 加 COM1 DSDT、e820、复位寄存器 0xCF9，以及镜像来自 loader 暂存（不重建）。它和 ARM 的 ADR-0039（DTB）对应，AMD-DM 会面对同一个选择。

### 片 L3 改动

- `common/vm/vm_lifecycle.c`、`include/vm.h`：`vm_guest_stop`；
- `arch/arm64/vmexit/vpsci.c`：改为调用它；
- `arch/x86/svm/svm.c`：0xCF9 端口和 `vm_id`；
- `arch/x86/guest/x86_boot.{c,h}`：追加 `hv.vm=`；
- `tests/host/x86_boot_test.c`；
- Makefile 规则和 sha256 文件；
- `tests/run_x86_linux_test.py`，以及 `run_linux_xvm_test.py` 的构造函数参数；
- `build.sh` 头注释里 libelf 的说明；
- ADR；
- spec / 架构文档。

风险 R2：通用代码里的停 VM 路径（arm64 的 `test-linux` 和 PSCI 场景都要重跑）；跨 pCPU 的 kick。

### L3 gate ① 评审（独立子代理，2026-12-02）

结论：**有条件通过**。1 个阻断、1 个主要、5 个次要、4 个 nit：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| B1 | 阻断 | Linux 在本平台上 `reboot -f` 走 EFI 再走 BIOS，从不写 0xCF9（草稿 gate 跑出来就是在这里超时） | 命令行加 `reboot=acpi`；更正 L1 决定 1 和 L2 决定 2；写进 ADR |
| M1 | 主要 | 两个 Linux VM 共用 pCPU 时，VM1 的 BSP 曾经三重故障（RIP 在 `pv_native_safe_halt` 的 `hlt` 之后） | 列为 L3 条目，先诊断（见下面“两个 VM 共用 pCPU”）；受时间盒约束 |
| m1 | 次要 | CPU_ON / SIPI 已过 OFF 检查时，会重新启动一个刚被停下的 vCPU | `vm_guest_stop` 上加 `shortcut:` 注记；arm64 也有同样的窗口 |
| m2 | 次要 | 停下的 vCPU 的 LAPIC 定时器仍在它的 pCPU 上触发 | 记为已知缺口（`park()` 也一样；Linux 自己重启前会屏蔽定时器） |
| m3 | 次要 | `vm_lifecycle_test` 链接不上，循环没有测试 | 链入 `vcpu_state.c`，桩出 `cpu_arch_kick` 和 percpu；测试四种情况（354 个断言） |
| m4 | 次要 | gate 的阈值与 spec 不一致 | 规则：RES 增长 ≥ 45（Linux 在 CPU1 已醒时会省一次 IPI，实测见过 49 / 50），循环 ≤ 10 s。时间上限证明唤醒及时，计数证明用的是 IPI。L2 要求的 `x86 guest up: 2 cpu` 由 `cpu/online` 和 dmesg 检查代替 |
| m5 | 次要 | hypervisor 的行可能插在 guest 行中间，`^` 锚点会漏 | 去掉 `^` |
| n1 | nit | “启动用时”包含了 VM0 的检查 | 改为该 VM 第一次回应时自己的 `/proc/uptime` |
| n2 | nit | 搬到通用代码的注释只讲 arm64 | 改成两个架构都适用 |
| n3 | nit | RTC 的说法 | 更正：约 1 s（`mc146818_get_time` 的 1000 ms 超时），与 TCG 无关 |
| n4 | nit | `poweroff -f` 没有关机路径，变成 HALT，`vm_list` 仍显示 on | 写入 ADR 和已知缺口 |

### L3 实现中的两个发现

**1. 两个 VM 共用 pCPU 时 host 崩溃（M1，没修好，转 [H-260](https://linear.app/jamestam/issue/H-260)）。**

- **现象**：
  - 多数时候 host 三重故障：刚 `#VMEXIT` 回到 `svm_run` 的 `vmsave`，取指就缺页，再取 IDT 的 #DF 项也失败。
  - 少数时候 guest 崩溃：从 `hlt` 醒来投递中断时取指缺页，或 `%gs:` 访问递归缺页。
- **诊断**：
  - QEMU 在故障处暂停后，host 页表和 `hsave` 都完好。
  - 两个 VM 分开 pCPU 时，6 / 6 通过；共用时 4 / 6 失败，`thread=single` 也失败。
  - 只有一个 VM 时，8 次启动都正常。
  - QEMU 9.2.4 在 VMRUN 和 `#VMEXIT` 上都清空 TLB。
  - 根因没有找到：可能在我们的 SVM 切换路径，也可能在 QEMU TCG 的 SVM。
- **决定（按时间盒，L3 预算 1 天已用完）**：
  - x86 Linux profile 把 VM1 钉到 pCPU2/3（`board.h` 的 `BOARD_LINUX2_VCPU_PCPU`，`vm_configs.c` 认它；arm64 不变，仍是 2x2-on-2）。
  - 共用 pCPU 的崩溃记为已知缺口，开 H-260，复现方法和下一步都写在票里。
- **对出口的影响**：H-258 的验收是“两个 VM 到 shell、焦点切换、SMP、跨 vCPU IPI”，不要求共用 pCPU。共用 pCPU 的调度在 `make test-x86` 里由测试 guest 覆盖（svm_xvm2 profile）。

**2. 控制台输入停顿（修好）。**

- **原因**：COM1 的接收靠 pCPU0 的调度 tick 轮询，而 tick 只在 pCPU0 有 vCPU 要跑时才武装。Linux 的 vCPU0 进入 tickless idle（HLT）后，输入可能等好几秒，gate 的命令就超时了。这是 HV-053 时写下的 `ponytail:` 限制。
- **修法**：x86 的 `uart_rx_irq_enable` 武装 pCPU0 上一个自己重新武装的 10 ms `hv_timer` 来排空 COM1，tick 里的轮询删掉。真机 FIFO 溢出的上限仍在 `shortcut:` 注记里。
- gate 自己也改了两处：
  - 等 shell 提示符出来再打字；
  - 先 `dmesg -n 1`，让内核消息不插进命令输出。

### L3 结果

- **`make test-x86-linux` 连跑 3 次绿**（VM1 在 pCPU2/3）：
  - 两个 VM 都起来两个 CPU；焦点切换后 `hv.vm=` 对应；
  - 每个 VM 的 50 次钉核运行，CPU1 的 RES 增长 53–57，循环 ≤ 1 s；
  - VM1 的 `busybox reboot -f` 让它停下（`vm_list` 显示 halted），VM0 仍然回应。
- **启动时间**（TCG，guest 自己的时钟，dmesg 里 `Run /init` 的时间戳）：两个 VM 都约 3.2 s（最后一轮 gate 连跑 3 次，3.1–3.2 s）。
- **真机没验证的项**：
  - ASID 按标签刷新（TCG 每次 VMRUN 全刷）；
  - NRIPS（TCG 没有，走解码长度）；
  - VMCB clean 位（TCG 忽略）；
  - TSC-deadline（guest 没有用）；
  - AVIC（没用）；
  - 0xCF9 在真机上的宽度和时序；
  - COM1 轮询在 115200 baud 粘贴时的 FIFO 溢出。

### L3 gate ② 评审（独立子代理，2026-12-02）

结论：**通过，需小改**。0 个阻断、0 个主要、4 个次要、4 个 nit：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 次要 | `build.sh` 说镜像可复现，其实内核和 busybox 嵌入了构建时间 | 改成“重新构建会改变哈希，要重新钉”；spec 的 L1 决定一并更正 |
| 2 | 次要 | 另一个 VM 的整行输出（`[vmN] …`）可能插进命令回应 | `cmd()` 同时滤掉 `[hv]` 和 `[vmN]` 开头的行 |
| 3 | 次要 | spec 的阈值、复用说明、启动时间口径和代码不一致 | 决定 5 改为 ≥ 45 / ≤ 10 s、x86 自己的 `topology`、dmesg 时间戳 |
| 4 | 次要 | 提交拆分需要按块暂存 | 照做：c1 带测试桩和链接行，c3 带 `x86_boot_test` 的期望值，其余测试进 c4 |
| 5 | nit | `dmesg -n 1` 之后等的提示符可能是旧的 | 改用带返回码检查的 `cmd()` |
| 6 | nit | 没有 `Run /init` 时报的是 `AttributeError` | 改为明确的断言 |
| 7 | nit | `hv_timer.c` 的规模注释没算 pCPU0 的控制台轮询 | 补上 |
| 8 | nit | `test-x86-linux` 与 `make test` 共用 `build/test-x86` | 不改（同类问题早已存在）；两者不同时跑 |
