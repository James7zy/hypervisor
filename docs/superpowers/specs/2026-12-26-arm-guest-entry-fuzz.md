# ARM：Guest 可达入口的随机健壮性测试

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

vGIC 寄存器帧和 vITS 命令已有随机测试（`vgicfuzz`、`vits_test`），其余 Guest 可达的 EL2 入口只有定向用例：
hypercall 与 SMCCC / PSCI、陷入的系统寄存器、vPCI ECAM 与 BAR 窗口、vUART、未映射地址的访问、非常规宽度与寻址方式的 MMIO。
一个没有特权的 VM 用任意参数访问这些入口时，EL2 不得 panic、挂死、越界，也不得影响别的 VM。

## 范围

1. 裸机场景：非特权 VM 以固定种子的伪随机序列走上述入口；另一个 VM 同时运行并校验自己的状态。
2. 期望：EL2 不 panic；肇事 vCPU 只收到架构规定的结果（返回错误码、UNDEF、abort）；旁观 VM 正常；结束后 hypervisor 仍能应答。
3. 失败时能按种子复现。跑在 `make test` 里的是短版本，长版本手动运行。
4. 发现的缺陷：小的在本片修；大的记为已知缺口，另开一片（范围锁）。

排除：会合法地终止或停住 VM 的调用（SYSTEM_OFF、CPU_OFF、GUEST_DONE）放进单独的步骤或跳过，并写明；Service VM 的特权
hypercall 参数（它是受信任的）只在有余力时用 host 测试覆盖。

## 验证

QEMU 与 RK3588 都跑；板上至多 2 次上电，不得写任何会改动真实设备或固件状态的寄存器。

## 真机发现与决定（2026-12-26）

RK3588 上 6 个种子有 5 个失败，QEMU 上看不到：Guest 关着 MMU（写内存不经过缓存）时，EL2 对 ISV=0 的访问自己取指解码，
`guest_insn_fetch` 却经 Normal-WB 的 RAM 窗口去读，可能读到缓存里的旧指令。RK3588 没有 FEAT_S2FWB，属性不会被强制统一。
原因起初是推断，后由同一次上电里的新旧对照证实（见“门禁与上板”）。

- **本片修**：读指令前用 `cpu_arch_dcache_clean` 清理并作废这一行（到 PoC）。脏行会先写回，Guest 开着缓存时结果不变。只影响 ISV=0 路径。
- EL2 读 Guest 内存的其它地方（vITS 命令队列、hypercall 缓冲区）只盘点，不在本片改；有缺口就记下。
- 场景补 `-mstrict-align`：MMU 关闭时非对齐访问在真机上会报对齐异常，QEMU 不报。
- **上电次数例外**：两次已用完（第一次停在场景自身的对齐问题），为验证修复再给 1 次；不再追加。
- QEMU 上种子 401 十次里有一次执行了旧指令（`hvc` 代替了 `ldrsw`），这条路径 EL2 不解码，单独查原因。

## 结果

**QEMU 上没有发现缺陷；RK3588 上发现了一个，本片已修。**

- **QEMU**：v2/v3 的短版（cortex-a76 和 cortex-a72）、v2 的 20 个长版种子（160 万步）和 v3 的 5 个长版种子全部通过。EL2 没有 panic 或挂死，调用返回值、读结果和寄存器保持都对，旁观 VM 完好，日志没有洪泛。
- **一次偶发失败**：QEMU 上有一次失败，最可能是 TCG 的自修改代码竞争，不是 hypervisor 的问题，见“QEMU 上的一次偶发失败”。
- **RK3588**：6 个种子里有 5 个报告“不写的寄存器变了”。原因是 ISV=0 解码读到缓存里的旧指令（见“真机结果”），本片修改 `data_abort.c`，板上对照运行确认修复有效。

“QEMU 上没有发现”只说明：在下文的入口、参数分布和断言范围内，这些步数里没有打出问题。它不说明 hypervisor 没有缺陷。QEMU 不模拟 cache，凡是依赖 cache 属性的问题它都看不到，这次板上的发现就是一例。场景看不到的东西见“仍不检查的”，没有覆盖的入口见“排除”和“已知缺口”。
场景确实能抓到错误：种下的 6 个 bug 全部被它抓到，见“种植的 bug”。

本片包含两个提交：
- 一个修复：`hypervisor/arch/arm64/vmexit/data_abort.c` 的 `guest_insn_fetch`；
- 一个场景：`test-qemu-gfuzz`（`tests/svm/cases/gfuzz.c`、`tests/svm/expect/gfuzz.txt`、`gfuzz-forbid.txt`、Makefile），已纳入 `make test`。

### 入口与覆盖

VM1 是 `svm_xvm` 剖面里的非特权 VM：没有 upcall，没有 `pt_bdf`，也不是 TEE client。它的 vCPU0 独占 pCPU2，vCPU1 与 VM0 的 vCPU0 共用 pCPU0。下表的入口都经 `handle_exit()`（`vmexit.c`）进入 EL2。

| EL2 入口（EC / 路径） | 已有定向覆盖 | 本场景 |
|---|---|---|
| EC 0x16 HVC → `handle_hvc`：SMCCC、PSCI、vendor UID、`hypercall_dispatch`（VM1 只能调 VERSION 和 VM_QUERY，其余返回 EPERM） | `hcall`、`psci`、`glog`；host：`hypercall_test`、`vpsci_test` | 函数 ID 有三类：已知 ID、已知 owner 加随机低 16 位、完全随机。x1..x7 取随机值或边界值。1/4 的调用用非零 `imm16`。`#0` 的调用按 ABI 校验 x0 |
| EC 0x17 SMC → `guest_skip_insn` + `smc_route`：OEN 0/4/5/6 由本地应答；48 及以上只为 TEE client 转发，且要求 `BOARD_SMC_FIRMWARE` | `psci`（SMC conduit）、`tee` / `tee_clients`、`glog`；host：`smc_route_test`、`optee_med_test` | 同 HVC。VM1 不是 TEE client，它的 SMC 一条都到不了固件 |
| EC 0x18 SYS64 → `handle_sysreg_trap`：TID3、TIDCP、TACR、TSW/TVM、TDA、TPM、RAS、LOR、GIC CPU 接口 | `traps`、`regtrap`、`undef`、`impdef`、`setway`、`debug`、`pmu`、`glog`；host：`id_filter_test`、`vdebug_test`、`setway_test` | MRS：Op0 2/3 的任意编码，ICC_IAR0/IAR1/NMIAR1 除外，1/4 取保留的 ID 编码。MSR：ID、IMPDEF（仅 QEMU）、PMU、BVR/BCR/WVR/WCR、RAS、LOR，以及 ICC_DIR / SGI1R / ASGI1R / SGI0R。DC ISW/CSW/CISW 用随机操作数。TVM 寄存器先读，再把读到的值写回 |
| EC 0x01 WFx → `handle_wfx` | `wfi`、`traps`、`ctxsw`、`wfe_wait` | 在 vCPU1 上武装 vtimer 后执行 WFI（vCPU1 的 WFI 会陷入） |
| EC 0x24/0x20 DABT/IABT → `mmio_handle_data_abort`：ISV=1 直接派发；ISV=0 取指解码；解码失败时注入 SEA 或 park | `mmio_isv0*`、`vgicfuzz`、`s2fault`、`s2bounds`、`mmio_fwd`、`mmio_pt`；host：`data_abort_test`、`insn_decode_test`、`vgic_mmio_test`、`vuart_test`、`mmio_test` | 指令形态：各种宽度的 LDR/STR、LDRS*、前/后变址、unscaled、LDP/STP（含跨页）、LDXR/STXR、LDAR/STLR、LSE LDADD、SIMD Q/D、LD1/ST1、DC ZVA/CIVAC/CVAC。目标：vUART、GICD、所有 GICR 帧、ITS 帧、PCIe 窗口、RAM 上下的空洞、IPA 空间之外。地址偏向区域末端和页边界，1/8 不对齐。另有跳进空洞的取指 |
| AArch32 EC 0x03..0x0C | `undef` 的 AArch32 部分 | 不覆盖 |
| SError、lower AArch32、未知 EC → park | `serror` | 只作为禁止输出 |
| vITS（GITS_* MMIO） | host：`vits_test`、`gic_its_test` | VM1 没有 vITS（`vits_present` 要求有 `pt_bdf` 或是 post-launched VM），ITS 帧在这里只是空洞 |

### 场景做什么

同一份源码用 `-DXVM_ID=0/1` 编出两个 guest。默认 CPU 是 cortex-a76，因为 LSE、RAS 和 LOR 只有在它上面才会进 EL2；`GFUZZ_CPU=cortex-a72` 可以换。

VM1 的两个 vCPU 各执行 `GFUZZ_STEPS` 步，过程如下：

1. 用 xorshift 生成一条或两条指令，后接 `ret`，写进本 vCPU 的代码槽，再执行 `dsb; ic iallu; dsb; isb`。
2. 装入 x0..x7，在 x8..x29 放金丝雀，然后 `blr` 到代码槽。
3. EL1 同步向量记录 ESR、ELR 和 FAR，然后步过出错的指令。取指 abort 时直接返回代码槽的调用者。

两个代码槽各自独占一个 4 KB 页（`fz_slot[2][1024]`），页里没有别的数据。guest 用 `-mstrict-align` 编译：EL1 关着 MMU 时数据访问都是 Device 类型，非对齐访问在真机上会报对齐异常。

每一步属于以下几类之一：调用、MRS、MSR、set/way、TVM 读后写回、访存、取指、WFI。

- TVM 一步：读 SCTLR、TTBR0/1、TCR、AFSR0/1、ESR、FAR、MAIR、AMAIR 或 CONTEXTIDR，再把读到的值写回同一个寄存器。HCR_EL2.TVM 要在做过一次 set/way 操作之后才置位。
- 取指一步：跳到空洞地址取指。
- GIC 现场恢复：场景写过 GICD、GICR 或 ICC 之后，在下一步之前重新初始化本 vCPU 的 GIC，把 PPI 27 的优先级设回 0xA0，并清除 active 状态。这样看门狗中断不会被场景自己的写关掉。
- 结束：vCPU1 做完自己的步数后执行 CPU_OFF。

VM0 的 vCPU0 是旁观者，与 VM1 的 vCPU1 共用 pCPU0。

- **检查内容**：在整个旁观期间循环检查自己的 x19..x28、v0..v31、FPCR/FPSR 和 TPIDR_EL1/TPIDRRO_EL0，同时统计 1 ms vtimer 的中断数。
- **结束条件**：用 `HC_VM_QUERY(1)` 读 VM1 的在线 vCPU 数，先看到 2 个、后来少于 2 个即结束，也就是 VM1 的 vCPU1 下线时。`GFUZZ_SECS`（默认 20）只是上限。
- **判 `BYSTANDER: intact` 的条件**：
  - 状态全部完好，且没有多余的中断；
  - 在上限之内等到 vCPU1 下线；
  - 每秒至少 100 次中断；
  - 最长一次离开 pCPU 不到 1 s。

  两个 VM 之间没有共享页，也没有共享 SPI，`VM_QUERY` 是现成而且最便宜的信号。

### 断言

- **调用（`#0`）**：x0 必须是 ABI 给出的值。
  - SMCCC_VERSION 和 PSCI_VERSION 返回 0x10001。
  - ARCH_FEATURES 只对 0x80000000 和 0x80000001 返回 0。
  - PSCI_FEATURES 对 EL2 实现的 PSCI 函数和 SMCCC_VERSION 返回 0。Linux 的 `psci_init_smccc` 依赖后一项。
  - 其余函数，以及 EL2 不服务的 owner，一律返回 NOT_SUPPORTED。
  - HC_VERSION 返回 0。Service VM 专用的 hypercall 返回 HC_EPERM。
  - VM_QUERY(0) 返回 EPERM，VM_QUERY(1) 返回 0，VM_QUERY(>1) 返回 ENODEV。
  - 未知的 hypercall 号返回 HC_ENOSYS。
- **寄存器保持**：x8..x29，以及指令不写的寄存器，都必须不变。SMCCC 调用前后 x4..x29 必须保持。x30 和 SP 不必另查：它们坏了，代码槽就回不来。
- **读**：MRS、TVM 读和内存读的目的寄存器事先装入随机值，读完成后必须改变。下列位置必须读出 0：
  - 14 个保留的 ID 编码；
  - vUART 未译码的偏移（0x04..0x17、0x4C..0xFDF；0x48 是 PL011 的 DMACR）；
  - VM1 两个 vCPU 之外的 GICR 帧。
- **异常**：只允许以下几类，必须在该指令上恰好发生一次，并且 x0..x29 不变。
  - MRS、MSR 和访存允许 UNDEF。
  - 访存还允许 EL2 注入的外部 abort（FSC 0x10），以及 EL1 的对齐（0x21）、地址大小（0x00..0x03）、原子/独占（0x35）错误。
  - 取指只允许外部 abort 或地址大小错误，且 ELR 和 FAR 都要等于跳转目标。
- **带写回的访存**：x0 必须等于架构规定的新基址。
- **看门狗**：每步武装一个 2 s 的 vtimer。中断如果落在代码槽地址上，说明这条指令永远完成不了。vCPU0 还监视 vCPU1，5 s 没有进展就报失败。
- **结束时**：VM1 打印 `GFUZZ: hypervisor still answers` 和各类结果的计数。
- **禁止输出**：`GFUZZ: FAIL`、`BYSTANDER: BAD`、`lower-EL exception`、`unexpected exit`、`[hv] BUG`、`!VEC`、`EL2 stack overflow`。
- **失败输出**：打印 `GFUZZ: FAIL vCPUn seed … step …: 原因`，然后是 insn 和期望的 x0，接着是 esr / elr / far 和 in / out 寄存器。

### 仍不检查的

- 非零立即数的 HVC/SMC 返回值。
- 答案随状态变化的调用，例如 CPU_ON、AFFINITY_INFO 等 PSCI 调用和 vendor UID。
- SIMD 加载的目的寄存器。
- MRS 读出的具体值：只查“变了”，以及 RAZ 位置读出 0。
- MMIO 读出的数据是否正确。
- EL2 内部的静默内存破坏：只有反映到上面这些可见结果上才会被发现。越界写进别处、但不改变 VM1 寄存器、读结果和旁观者状态的情况，发现不了。
- 旁观者只查自己的寄存器、计时和调度间隔，不查自己的内存和 vGIC 状态。
- 保留 ID 编码表取自 ARM ARM 的分配。以后的架构版本如果分配了其中某个编码，RAZ 断言会误报，届时先核对再判定。预装随机值“读后必须改变”的误报概率是 2^-64。

### 排除

- 合法地结束或停住 vCPU / VM 的调用：PSCI CPU_SUSPEND、CPU_OFF、SYSTEM_OFF/OFF2、SYSTEM_RESET、SYSTEM_RESET2 type 0、SYSTEM_SUSPEND、CPU_FREEZE、CPU_DEFAULT_SUSPEND、对 vCPU1 的 CPU_ON，以及 HC_GUEST_DONE。
- 以下写操作：vUART DR（会打印），ACTLR_EL1，OS lock、DBGPRCR 和 MDSCR_EL1。读操作排除 ICC_IAR0/IAR1/NMIAR1（读会 ack 中断）。
- 不进 EL2 的 SEVL+WFE 和 PRFM 已经去掉。vCPU0 的 WFI 不陷入，所以 WFI 只在 vCPU1 上生成。
- 不触及真实固件：VM1 的 SMC 一条都不转发，IMPDEF 寄存器的写只在 `CONFIG_BOARD_QEMU_VIRT` 下生成。

### 运行与复现

`make test` 跑的是短版：seed 1，每个 vCPU 1500 步，旁观上限 20 s，QEMU 窗口取 `SVM_TEST_TIMEOUT`，默认 30 s。
长版和复现某个种子都用 Makefile 注释里的形式：

```sh
make test-qemu-gfuzz GFUZZ_SEED=7 GFUZZ_STEPS=200000 GFUZZ_SECS=300 SVM_TEST_TIMEOUT=360 [GFUZZ_CPU=cortex-a72]
```

- **参数记录**：参数写进 `build/test-gfuzz/gfuzz/.args`，参数一变，两个 guest 都会重编。
- **复现**：用失败行里的 seed，CPU 与当时一致，步数不少于失败行的 step。
- **两个时限**：`GFUZZ_SECS` 要盖住 vCPU1 做完的时间，否则旁观者报 `still on`。`SVM_TEST_TIMEOUT` 要再长一些。

### 板级地址

`gfuzz.c` 顶部有一个 `#ifdef CONFIG_BOARD_RK3588` 宏块，取值来自 rk3588 的 `board.h`：

| 宏 | QEMU virt | RK3588 |
|---|---|---|
| `UART` | 0x09000000 | 0xFEB50000 |
| `GICD` | 0x08000000 | 0xFE600000 |
| `GICR` / `GICR_FRAMES` | 0x080A0000 / 4 | 0xFE680000 / 8 |
| `GITS` | 0x08080000 | 0xFE640000 |
| `HOLES` | PCIe ECAM 0x3F000000+16M、BAR 0x10000000+0x2EFF0000、设备区 0..1G | PCIe config 0xF4000000+2M、BAR 0xF4200000+14M、设备区 0xF0000000+256M |

`SGI_FRAME(cpu)` 由 `GICR` 推出。`svm_lib` 里 UART 和 GIC 的地址不在这个宏块里，要随板子一起改。板上运行用的是一份板级副本（`rk3588-gates/gfuzz/board/gfuzz-board.diff`，不提交），它额外做了三件事：
- 改 `svm_lib` 的地址；
- 把 VM1 的 vCPU 放到 pCPU 4（A76，独占）和 pCPU 0（A55，与旁观者共用）；
- 在第二个 HC_GUEST_DONE 之后经固件 SYSTEM_RESET 复位。

### 结果数据（D 上单 slot）

| 运行 | 参数 | 结果 |
|---|---|---|
| 短版，提交后的树，正式检查脚本 | seed 1，每个 vCPU 1500 步，a76 / a72 | 两次都 ALL PASS |
| 短版，草稿副本，打印输出 | 同上 | a76：UNDEF 552、SEA 865、对齐 25、其他 abort 97。a72：UNDEF 646、SEA 803、对齐 6、其他 abort 84。VM1 两个 vCPU 分别用时 78/1075 ms（a76）和 75/1071 ms（a72）。旁观者分别持续 1084/1081 ms，各收到 998 次中断，最长离开 5 ms |
| v2 门禁，d5a120fd | `make test` ×2、`make test-linux` ×1、短版 ×14、长版 seed 301..310 | 全部 rc=0；`make test` 每次 60 行 `ALL PASS` |
| v3 短版和长版，提交后的测试树（修复之前） | 短版 a76 / a72；长版 seed 401..405，每个 vCPU 40000 步，`GFUZZ_SECS=80` | 7/7 ALL PASS |
| 长版 20 种子，草稿副本 | seed 201..220，每个 vCPU 40000 步，`GFUZZ_SECS=80`，`SVM_TEST_TIMEOUT=100`，奇数种子 a76、偶数 a72，每个种子 101–102 s | 20/20 ALL PASS，没有一行 FAIL/BAD 或禁止输出，20 次都打印了 `BYSTANDER: intact` |

- **VM1 用时**：长版里 vCPU0 用了 1.5–1.7 s，vCPU1 用了 4.5–28.2 s。vCPU1 与旁观者分时共用 pCPU0，WFI 步和陷入的频率决定它拿到多少时间。
- **旁观者**：每次都在 vCPU1 下线时结束（4.5–28.2 s），所以旁观窗口总是盖住整个 fuzz。中断频率每秒至少 619 次。最长离开 pCPU 13 ms（seed 215），其余 ≤ 12 ms。
- **日志**：每次运行有 103–111 行 `[hv]`，按 `vm_log_ok` 限流。
- **所用的树**：
  - 长版和计数输出在草稿副本上运行。它的 hypervisor 已带 42786627 的 BHB 修复（日志里有 `guest exits clear the branch history`）。草稿副本已删除，无法再与提交的源码比对。
  - v2 提交后的树跑过两次短版和 v2 门禁。v3 提交后的测试树跑过短版和 seed 401..405，hypervisor 都还没有修复。修复之后的 QEMU 结果见“门禁与上板”。
- **v1**：第一版在 seed 101..150 上跑过 50 个种子（每个 vCPU 60000 步，hypervisor 基于 e4ee6b26），全部通过。它的断言比 v2 少，见下文。

### 真机结果（RK3588，ROC-RK3588-RT）

在 d5a120fd 加板级副本上跑 seed 401..406，每个 vCPU 40000 步，共上电 2 次（预算内）。
运行之前做过安全审查：VM1 的 SMC 一条都不转发；SGI 只会挂到 VM1 自己的 vCPU；TVM 只写回原值；空洞都在 VM1 的 stage-2 之外；生成的步骤在 host 上回放过，不会访问 VM1 自己的 RAM。

- **第 1 次上电**：问题出在场景自身。seed 401 的两个 vCPU 在设好 VBAR_EL1 之前就进了 EL1 异常，随后去 IPA 0x200 取指，触发 s2 fault。
  - 原因：guest 当时没有用 `-mstrict-align` 编译，GCC 把写槽的两个 `ret` 合并成一条 8 字节的 `stur x14, [x7, #4]`。MMU 关闭时，这是一次非对齐的 Device 存储，真机报对齐异常，QEMU 不报。
  - hypervisor 的处理是对的：VM1 被停住，旁观者 `intact`，VM0 正常结束。
- **第 2 次上电**（加了 `-mstrict-align`，唯一的一次重试）：6 个种子都经固件复位回到了 U-Boot，每个种子都打印了 `GFUZZ: hypervisor still answers` 和 `BYSTANDER: intact`。没有 SError、unexpected exit、`[hv] BUG` 或 panic。
  - seed 403 全部通过（UNDEF 14991、SEA 23242、对齐 3088；旁观 24947 ms）。保留 ID 的 RAZ 断言在 A76 和 A55 上都成立。
  - 另外 5 个种子都报 `a register it does not write changed`，出错的都是 EL2 自己解码（ISV=0）的、对模拟设备的访问：

| seed | vCPU | step | 指令与地址 | 结果 |
|---|---|---|---|---|
| 401 | vCPU0（A76） | 56 | `LD1 {v5.16b}, [x0]`，GICR 末尾 0xfe77fff8 | x0 变成 0xfe780048，x7 从 1 变成 0 |
| 402 | vCPU0（A76） | 12382 | `STP w4, w5, [x0, #0x1c]!`，GICR 帧 2 | x0 没有写回 |
| 404 | vCPU1（A55） | 1546 | `LDP x5, x6, [x0, #0x130]`，0xfe690280 | x5/x6 没变，x1 变成 0，x7 变成 0x2001，像是执行了 `LDP x7, x1` |
| 405 | vCPU1（A55） | 31 | `STR d1, [x0]`，vUART 0xfeb50eb0 | 同一时刻 vCPU0 也失败了 |
| 406 | vCPU1（A55） | 39 | `ST1 {v5.16b}, [x0]`，GICR 帧 3 | x0 变成 0xfe6fa648 |

每次失败之前，同一个 vCPU 都做过一次 set/way 操作（分别在第 52、12345、1476、29、28 步），两者之间没有别的模拟访问。

**原因（已由修复后的对照运行确认；旧行从哪来没有逐次证明）：**

1. `guest_insn_fetch` 经本 pCPU 的 RAM 窗口读取指令，而这个窗口映射为 Normal-WB（`cpu_arch_map_ram`）。
2. guest 的 SCTLR_EL1 = 0，所以它用 Device/非缓存的存储写代码槽。
3. RK3588 没有 FEAT_S2FWB，stage-2 不会强制统一属性。
4. 模拟 set/way 的 clean 会把 VM 的整个 2 MB RAM 以 WB 映射进同一个窗口。映射期间分配下的行留着槽里的旧字，之后在同一地址做 ISV=0 解码时，EL2 读到旧字，模拟了另一条指令。

影响只限于出错 vCPU 自己的寄存器，以及这个 VM 本来就能访问的设备，没有看到隔离被破坏。

**EL2 解码的是哪条旧指令：** 在 host 上用同一个生成器重放种子，再用 EL2 的 `insn_decode.c` 逐条核对该槽以前的内容。能读清的 5 次失败都对得上
槽里以前的某条指令（402 有 4 个候选；405 vCPU1 的输出与另一个 vCPU 交错，读不清）。它不一定是 EL2 上一次读到的那条：401 是第 17 步的，404 是第 10 步的，
之后 EL2 在这个槽还解码过。中间那些解码若也读到旧字，只会给 guest 一个外部 abort，而场景对内存步骤一律接受外部 abort，看不出来（已知缺口 6）。

**修复：** 读取指令前，用 `cpu_arch_dcache_clean`（`dc civac` + `dsb sy`）把这个字所在的行清理并作废到 PoC。
- guest 开着缓存时，脏行先写回，结果不变；
- 读取仍是屏障之后的一次 32 位加载；
- 一条 A64 指令不会跨两行；
- 只影响 ISV=0 路径。

**为什么 QEMU 看不到：** QEMU 不模拟 cache，EL2 的 WB 读和 guest 的非缓存写看到的是同一份内存。按属性才会出现的不一致，只能在真机上出现。

### QEMU 上的一次偶发失败

在板级副本的 QEMU 对照（twin）上跑 seed 401（a76），第 1 次启动在 vCPU1 第 1563 步失败：
- 指令是 `ldrsw x5, [x0]`，x0 = 0x080f0418；
- 结果 x0 = -1，x5 没变，也没有 EL1 异常；
- 这正是上一步 `hvc #0`（x0 = 0x080f0418，未知 fid，返回 NOT_SUPPORTED）的样子，也就是执行了槽里的旧指令。

这条访问是 ISV=1，EL2 不解码，与上面板上的问题不是同一条路径。

**频率：**
- 同一个 seed 在旧布局上一共启动了 10 次，失败 1 次（twin 复位后又启动 7 次，另有两次带控制台的重跑）；
- 之后又启动了 100 次（不钉 CPU 86 次，`taskset -c 0` 14 次），没有一次槽失败。钉 CPU 时有 1 次 `BYSTANDER: BAD`（间隔 6134 ms），是 host 线程被饿死，不是场景失败。

**怀疑的原因（源码分析，没有复现，未证明）：** QEMU MTTCG 的自修改代码竞争。

- 在 `accel/tcg/cputlb.c` 的 notdirty 写里，`cpu_physical_memory_is_clean()` 的检查在 TLB 锁之外，然后才 `tlb_set_dirty`。
- 如果两步之间另一个 vCPU 线程在同一页生成了第一个 TB，写的那个 vCPU 会清掉自己刚加上的 NOTDIRTY。之后它再写这一页，旧 TB 就不会失效。
- 这要求两个 vCPU 都在同一页里写和执行，旧布局正好满足：两个槽和 `fz_rec` 等数据同在一页。

场景的指令序列（`dsb ish; ic iallu; dsb ish; isb`）在架构上足够，hypervisor 里也没有找到会恢复旧 ELR 或旧寄存器的路径。

**v3 的处理：** 让每个代码槽独占一页，这个交错就不可能出现。这是成本低、方向对的改动，但没有证明它能消除这个失败。

### 种植的 bug

都在草稿副本上种植，不提交，用 seed 1 的短版运行。

| 种植 | 改动 | 结果 |
|---|---|---|
| 去掉角色门 | `hypercall.c` 的 `hypercall_dispatch` 不再检查 `roles & caller_roles` | step 17 抓到：`SMC #0`，x0 = 0x86000402（HC_VM_IRQLINE，Service VM 专用），期望 0xff..fe（EPERM），实际 0xff..ff（HC_EINVAL：调用真的进了处理函数） |
| 模拟读不写 Rt | `data_abort_mmio.c` 的 ISV=1 路径对 8 字节读不写 `regs->x[srt]` | step 169 抓到：`ldr x5, [x0]`，x0 = 0x09000da5（vUART），x5 没变 |
| hypercall 改写别的寄存器 | `vmexit.c` 在 hypercall 返回后执行 `regs->x[9] = 0` | step 17 抓到：`x8..x29 changed`，x9 = 0 |
| 缺边界检查 | `vgic_v3_mmio.c` 的 GICR 帧检查从 `cpu >= nr_vcpus` 改成 `cpu >= 4` | step 101 抓到：`ldarb w4, [x0]` 读 GICR 帧 2 的 0x080E0004，读出 0x3b，触发 RAZ 断言 |
| 缺 PC 步进 | `handle_sysreg_trap` 的 RAZ/WI 分支写完 Rt 后直接返回，不步进 PC | step 21 被看门狗抓到：`the instruction does not complete`。旁观者 20 s 后报 `VM1's vCPU1 still on` 和 `BAD` |
| 寄存器提前提交 | ISV=0 解码路径把基址写回挪到派发之前 | step 1 抓到：`a faulting instruction changed a register`（`strh` 后变址，x0 改变） |

“模拟读不写 Rt”起初对所有 ISV=1 的读都去掉 Rt 写。结果 vUART 的 FR 读不出 TXFF=0，两个 guest 的打印都卡住，连第一行都没有：能看出出了问题，但报不出是哪一步。所以后来把这个 bug 收窄到 8 字节读。

**第一版漏了什么。** 第一版只查异常类和寄存器是否被破坏，不查调用和读的结果，金丝雀也只有 x10..x15，所以按它的断言推断，前三个种植 bug 它都看不出（未在第一版上实测）。评审指出后加了按 ABI 校验 x0、读必须改变目的寄存器和 x8..x29 金丝雀：随机测试能发现什么，取决于每一步检查了什么结果，而不只是有没有崩。

### 门禁与上板

门禁跑的是 a48f41ea + a086c40f，与合入的 f8452132 + 3aa9b1c0 内容相同，只改了提交信息。

- QEMU（D）：`make test` ×2，各 60 行 `ALL PASS`；`make test-linux`；30 分钟 soak（1801 s，30 个样本）；`dm_tee`，全部通过。
  新布局的种子 401 在另一个 slot 有负载时启动 30 次，0 次失败。
- 本机：host-test 98 行 PASS，静态检查与两个板子的 `-Werror` 构建通过；x86 与 develop 一致。
- RK3588（第 3 次上电，按上电次数例外），三段串在同一次上电里：
  1. 对照：旧 hypervisor 加新场景，种子 401、402、405，**3/3 失败**，步数与上一轮相同；
  2. 修复：同样的 guest，种子 401..440，**40/40 通过**（每个 vCPU 40000 步，共 14 分钟），旁观者都完好；
  3. Linux 回归通过（`HV_SEA=1`）：VM0、VM1 都应答，外部 abort 检查通过，没有 `unhandled sysreg`、Oops 或 lower-EL exception。
- 评审：修复与场景都是 PASS。错误解码不破坏隔离：读写方向、FAR、IPA 和页边界都另外核对，guest 也本来就能直接写出那条指令。

### 已知缺口

1. `svm_xvm` 剖面下 VM1 没有 vPCI 和 vITS，PCIe 窗口和 ITS 帧都只作为空洞覆盖，§问题里列出的 vPCI ECAM 与 BAR 窗口没有打到。要覆盖 vPCI，需要换一个带 `pt_bdf` 的剖面（例如 `svm_smmu`），另开一片。2026-12-26 补：已由 [vPCI 与 vITS 随机测试](2026-12-26-arm-vpci-fuzz.md)（`test-qemu-pfuzz`，`svm_smmu` 剖面）覆盖，MSI-X 表陷入除外。
2. ~~Service VM 的特权 hypercall 参数没有做模糊测试。§范围允许只用 host 测试覆盖，本片没有做。~~ 2026-12-26 补：已由 host 测试覆盖，并修了 IRQLINE / INJECT_MSI 与 reset / destroy 的竞态，见[hypercall 随机测试](2026-12-26-hypercall-fuzz.md)。
3. AArch32 的入口不在场景里。2026-12-28 补：EL0 的 AArch32 退出（EC 0x03–0x06、0x08、0x0C，以及被模拟的 AArch32 访存）已由 host 测试随机覆盖，见[退出处理的随机测试](2026-12-28-trap-fuzz.md)；QEMU 场景仍不含。
4. vITS 的 `its_mem` 不遵守 guest 给出的表属性。涉及的表有：命令队列，DT/ITT/集合表，以及 GICR_PROPBASER 指向的 LPI 配置表。
   - guest 在 GITS_CBASER/GITS_BASER/GICR_PROPBASER 里写的 cacheability 和 shareability 被原样存下、读回，EL2 一律用 WB 访问。按 IHI0069，这些字段就是访问该表时使用的属性。
   - guest 如果写 nC 或 Device，并以非缓存方式写表，EL2 可能读到旧数据。
   - Linux 写的是 RaWaWb、Inner Shareable，不受影响。
   - 另一片处理。
5. io_req 页的内存属性没有写进 ABI（ADR-0022、`io_req.h`）。
   - 这些页只映射进 VM0（Service VM）的 stage-2（`stage2.c` 的 `m->id == 0` 分支），属性是 WB；EL2 也以 WB 访问。
   - 属性不一致只可能来自关着 MMU 运行的 Service VM。Linux 的 hsm 驱动按 RAM（WB）映射，不受影响。
   - 修法是双方在 ABI 里约定属性，或者由 EL2 civac。

6. 场景对内存步骤一律接受外部 abort，所以“本该成功的模拟访问被错误地拒绝”看不出来。2026-12-26 补：已关闭。对 vGIC（GICD、全部 GICR 帧）和 vUART 窗口里对齐、不跨页的单寄存器或 pair 访问，外部 abort 改判失败（[vPCI 与 vITS 随机测试](2026-12-26-arm-vpci-fuzz.md)）。

第 4、5 两项记在[缺口盘点](../../reference/arm/gap-analysis-vs-xvisor-bao.md) §3 的“guest cache 维护”一行。

EL2 读写 guest RAM 的其余路径也盘点过：
- hypercall 参数全部走寄存器；
- `scrub_chunk` 写完后会 clean 到 PoC；
- 启动镜像的拷贝发生在 guest 运行之前；
- DM 路径不读写 RAM 的内容。

以上四类都没有问题。sbuf 只供开着缓存的 Service VM 使用，属于 ABI 没有写明的约定，不算缺口。`optee_copy` 遇到关着缓存的 guest 时可能读到旧数据，但 OP-TEE 自身的 ABI 要求共享内存是 Normal WB，违反约定的是 guest。
