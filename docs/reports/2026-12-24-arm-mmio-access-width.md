# ARM：模拟 MMIO 的访问宽度与符号扩展

> 日期：2026-12-24。关联：HV-1（CPU 虚拟化与 VM 管理）。设计见 [spec](../superpowers/specs/2026-12-24-arm-mmio-access-width.md)；
> 调查与 RED 见 `hv-artifacts/rk3588-gates/mwid/red/scope.md`。fix `daf70e8a`，test `e45f710a`，基于 develop `fc2867da`。
> 来源是 [AArch32 EL0 报告](2026-12-24-arm-aarch32-el0-exits.md)已知缺口里的「有符号和窄宽度的 MMIO 读写」一条。

## 以前 guest 拿到的是什么（D 上复现）

develop `fc2867da` 上，三处毛病都复现了，EL2 自己模拟的设备和转发给 DM 的设备都有。

**EL2 模拟的设备**：undef 场景第 13–15 步，用 vUART 的 IBRD（能存 32 位值）当载体（`red/develop-undef.log`，6 项 `WIDTH:` 检查全部失败）：

- 写入 0x8180 后，`ldrb w` 应得 0x80，`ldrh w` 应得 0x8180，`ldrsb w/x` 应得 0xFFFFFF80 / 0xFF…FF80，`ldrsh w/x` 应得 0xFFFF8180 / 0xFF…8180。develop 上这几条读到的全是 0x8180：**没截断到访问宽度，也没做符号扩展**。
- 写入 0x80000001 后 `ldrsw x` 应得 0xFFFFFFFF80000001，develop 得到 0x80000001。
- x1 = 0xAAAABBBBCCCC1234 时，`strb` 后读回应为 0x34，`strh` 后应为 0x1234；develop 两次都是 0xCCCC1234：**写没截断**。ISV=0 的写回形式 `strb w,[x],#0` 同样出错，所以 ISV=0 路径只有读是对的（`insn_value`），写也不截断。

**转发给 DM 的设备**：mmio_fwd 场景（`red/develop-mmio-fwd.log`）。service 对 7 个窄读都回 0xDEADBEEF80008180，再检查 3 个窄写收到的值：

- `FWD: vm1 narrow loads ok` 没有出现：窄读拿到了 DM 的整个值；
- `FWD: vm0 narrow stores ok` 没有出现，service 端打了 3 次 `FWD: FAIL narrow store value`：DM 收到的不是访问宽度的字节。日志不打印收到的值；test 提交的说明里写的是一个字节写收到 0xccccdd5a，字节以外的位没有截掉。

**host 测试**：用 develop 原有的 completion 函数链接 RED 测试后跑（`red/develop-host-runtime.log`）：3820 条断言里 32 条失败，ISV=1 读、转发完成、三条写路径都有；只有 ISV=0 读全部通过。

## 谁受影响

**今天的 Linux guest 基本碰不到**：

- `readb/readw/readl` 用的是无符号的 `ldrb/ldrh/ldr`，不触发符号扩展问题；
- `writeb(u8)` 写出去的寄存器高位本来就是 0；
- Linux 只用架构允许的宽度访问 GIC 和 PL011。

受影响的是裸机程序、其他操作系统，或者 C 代码里经过 `volatile s16 *` 之类的有符号访问。上一片之后，AArch32 EL0 的写也受影响：从 AArch32 进来时 x0–x14 的高 32 位是 UNKNOWN，以前会整个交给设备。

设备一侧（scope.md 第 2 节逐个查过）：vUART PL011 对任何宽度都返回 u32、对 strb/strh 存整个 u32，所以确实会错；vwdt 窄访问时也错；vGICD/R 只在架构不允许的宽度上错；ECAM、MSI-X 表、vITS 和 DM 的 virtio-mmio / virtio-pci 自己按宽度处理，本来就对。

## 现在的规则

规则同 KVM 的 `vcpu_data_guest_to_host`（写）和 `kvm_handle_mmio_return`（读），只支持小端 guest。

**写**（`width_mask`）：

| 访问宽度 | 交给设备或 DM 的值 |
|---|---|
| 1 字节（STRB） | 源寄存器的低 8 位 |
| 2 字节（STRH） | 低 16 位 |
| 4 字节（STR W） | 低 32 位 |
| 8 字节（STR X） | 整个 64 位 |
| 源寄存器是 XZR | 0 |

**读**（`load_value(raw, size, sign, xreg)`）：先截断到访问宽度，有符号读再做符号扩展，目标是 W 寄存器时只留 32 位：

| 指令 | 目标 | 寄存器得到的值（设备返回 `raw`） |
|---|---|---|
| LDRB / LDRH / LDR W | W | `raw` 的低 8 / 16 / 32 位，零扩展 |
| LDR X | X | 整个 `raw` |
| LDRSB / LDRSH | W | 低 8 / 16 位符号扩展到 32 位，高 32 位为 0 |
| LDRSB / LDRSH / LDRSW | X | 低 8 / 16 / 32 位符号扩展到 64 位 |
| 目标是 XZR | — | 不写 |

- ISV=1 时宽度、符号、目标宽度分别取自 ESR 的 SAS、SSE、SF；ISV=0 时取自解码出的指令。
- 不合常理的 syndrome 也不能把值变宽：SF=0 一律只留 32 位，8 字节访问不做符号扩展。
- AArch32 的访问 SF=0，所以 LDRSB/LDRSH 扩展到 32 位，和架构一致。

## 哪些路径共用这套规则

| 路径 | 写 | 读 |
|---|---|---|
| ISV=1，EL2 模拟的设备 | 取寄存器时 `width_mask`，再交给 `mmio_bus_dispatch` | `load_value`，用 ESR 的 SAS/SSE/SF |
| ISV=1，转发给 DM | 同一个 `acc.data`（已截断）交给 `mmio_forward` | 完成时 `vcpu_arch_io_complete` 用发布时存下的 `io_esr` 的 SAS/SSE/SF 调 `load_value` |
| ISV=0（解码路径） | `mmio_handle_insn` 取数据时 `width_mask` | `insn_value` → `load_value` |

- ISV=0 的解码路径只服务 EL2 自己的设备，不转发（本片没改）：没有设备时和其他未处理的 translation fault 一样，向 guest 注入同步外部 abort（[外部 abort 报告](2026-12-24-arm-external-abort.md)）。从 AArch32 来的 ISV=0 访问不解码，同样注入外部 abort。
- `vcpu_arch_io_complete` 从 `guest/vm.c` 搬到 `data_abort_mmio.c`，紧挨着 `mmio_forward`，这样 host 测试能直接调用它；它的步长原来就取自 `io_esr`。
- vCPU 不在等待时它照旧什么都不做：hypercall 在调用它之前就拒绝了给已停止或已复位 vCPU 的完成。

```mermaid
flowchart LR
    G["guest 的 LDR*/STR*<br/>（Stage-2 abort）"] --> S{"ISV？"}
    S -->|"1"| W1["写：width_mask(x[srt], SAS)"]
    S -->|"0"| D["解码指令"] --> W0["写：width_mask(x[rt], size)"]
    W1 --> B{"EL2 有设备？"}
    B -->|有| DEV["mmio_bus_dispatch"]
    B -->|没有| FWD["mmio_forward<br/>存 io_esr"]
    DEV --> L1["读：load_value(SAS, SSE, SF)"]
    FWD -->|"DM 应答，HC_IO_REQ_DONE"| C["vcpu_arch_io_complete<br/>load_value(io_esr 的 SAS, SSE, SF)"]
    W0 --> DEV0["mmio_bus_dispatch"] --> L0["读：insn_value → load_value"]
    L1 --> R["写回 x[rt]，guest_skip_insn"]
    C --> R
    L0 --> R
```

## 为什么不放进 common/io

- 公共的 `mmio_bus_dispatch` 覆盖不到转发：`mmio_forward` 不经过总线，所以 arm64 无论如何都得在取寄存器的那一处截断。
- x86 已经在自己的模拟器里截断（PIO 的 `rax & mask`、MMIO 的 `size2mask`），放进公共层对它是重复的。
- “寄存器到数据”这一步本身就和体系结构相关，所以放在 arm64 的 `data_abort_mmio.c`。
- 不改 vUART、vwdt 等处理函数：公共的截断已经保证 guest 看到的值是对的。

## 裸机镜像现在带着清零的 .bss

- SVM 裸机用例没有共用的启动代码，每个 case 的 `_start` 是 C 函数，hypervisor 直接跳过去，**没有代码清零 .bss**。
- QEMU 的 RAM 是零，所以一直看不出来；U-Boot 把镜像装进的板上 DRAM 不是零。上一片在 RK3588 上，undef 场景的计数器因此一开始就是脏的，大部分检查打印了 `CHECK FAILED`（[AArch32 EL0 报告](2026-12-24-arm-aarch32-el0-exits.md)）。
- 现在 `tests/svm/svm.lds` 在 `.bss` 之后放了一个装载的字节（`.bss_fill : { BYTE(0) }`），于是 `objcopy -O binary` 会在 `.bin` 里把 `.bss` 填成零；它前面的所有地址都不变。`COMMON` 也并进了 `.bss`。
- `s2perm.lds` 不用改：它的 probe 页在 `.bss` 之后，本来就把 `.bss` 填进了镜像。
- 用 `svm.lds` 的镜像都受益（hcall、ioreq、mmio_fwd、pause_*、undef、pmu、tee 等，scope.md 列了全部）。`tests/arm64/vspi`、`irqinj` 的入口汇编自己清 .bss；x86 测试 guest 没有 .bss。

## 测试（`e45f710a`）

- **host 测试**（`tests/host/data_abort_test.c` 的 `test_access_width`）：
  - 10 种读（ldrb、ldrsb w/x、正数的 ldrsb、ldrh、ldrsh w/x、ldr w、ldrsw、ldr x），每种走三条路径：ISV=1 本地设备、ISV=0 的写回形式、转发后经 `vcpu_arch_io_complete` 完成；
  - 4 种宽度的写，同样走三条路径；
  - 转发完成的步进：ITE 块里的 16 位 T32 ldrh，ELR+2，ITSTATE 0x0C→0x18；第二次应答不改变任何东西。这补上了上一片“完成时的跳过没有 host 测试”的缺口；
  - 目标是 XZR（SRT 31）的转发读：完成时不写任何寄存器（`x[31]` 的位置是 SP_EL1，必须不变），ELR+4；
  - 原来期望“整个寄存器交给设备”的几行改成期望访问宽度的字节。
- **QEMU 场景 `test-qemu-undef`**：第 13–15 步，用 vUART 的 IBRD 做 LDRB/LDRH/LDRSB/LDRSH/LDRSW（W 和 X 目标）和 STRB/STRH（其中一个是写回形式），期望文件加了 6 行。UART 基址收成一个 `VUART` 常量，板上只改一行。
- **QEMU 场景 `test-qemu-mmio-fwd`**：service 用一个 64 位值应答 7 个窄读，并检查 3 个窄写的值；期望文件 `handled 2` 改成 `handled all`，另加 2 行。
- **链接脚本**：`tests/svm/svm.lds`，见上一节。
- **Linux 门禁读 trace 的方式**：`run_linux_xvm_test.py` 的 `hex_records` 换成 `od_bytes` / `od_read`，`run_x86_linux_test.py` 跟着改。trace 文件改用 `od -Ad` 输出，按每行开头的偏移拼回字节：只认完整的 od 行，同一偏移出现两次必须一致；有缺口就重读（最多 3 次），仍不完整则失败。原因见「门禁」。
- 只有 fix 一个提交时 host-test 不过（`green/fix-alone-host-test.log`：`data_abort_test` 3708 条断言 3 条失败），因为旧测试有几行钉住了“整个寄存器交给设备”；fix 加 test 一起才通过。

## 门禁

证据在 `hv-artifacts/rk3588-gates/mwid/`：`gate/sum`、`board/sum` 跑在 `572f1e4e` 上，`green/` 的 r4 和 `lin-*`、`x86-svm` 跑在 `e45f710a` 上。两个 test 提交只差 XZR 那一例 host 测试和 Linux 门禁的 trace 解析，fix 都是 `daf70e8a`。

### D 上的 QEMU

| 项目 | 提交 | 次数 | 结果 |
|---|---|---|---|
| `make test` | `572f1e4e` | 1 | ALL PASS，rc=0，701 s。undef 的 6 条 `WIDTH:` 和 mmio_fwd 的 `FWD:` 窄访问行全部 PASS。pause_fault 的 `FAIL: service reported quiescence` 是该场景预期的负例 |
| `make test-linux` | `572f1e4e` | 3 | 全部 rc=0（364 s、340 s、344 s）；每次的串口记录都保留了下来 |
| `make test-soak` | `572f1e4e` | 1 | rc=0，1816 s |
| OP-TEE `dm_tee` | `572f1e4e` | 1 | rc=0 |
| `make test-linux` | `e45f710a` | 2 | 都是 `Linux XVM PASS`，rc=0 |
| `make X86=svm test-x86-linux` | `e45f710a` | 1 | rc=0 |
| `make host-test` | `e45f710a` | 1 | rc=0；`data_abort_test` 3822 条断言 0 失败 |
| 静态检查（`checks-r4.log`） | `e45f710a` | 1 | 通过，含 struct 偏移检查 |
| x86 | `572f1e4e` | — | 没有在 D 上跑 VMX：与 develop `fc2867da` 相比，4 个 profile 的 x86 hypervisor ELF 和全部 30 个 `.bin` 逐字节相同 |

**GREEN 第一次 `make test-linux` 失败**（`green/test-linux.log`，rc=2）：`run_linux_xvm_test.py` 的 `hex_records` 抛出 `ValueError: non-hexadecimal number found in fromhex()`。那次的串口记录没有留下，所以**原因是从代码推出来的，没有直接看到**：控制台上一次 printk 截断了 guest 正写着的那一行 od 输出，留下的残片里带着非十六进制字符，而旧的 `hex_records` 只滤掉以 `[hv]` 开头的行。之后在旧解析下又跑了 4 次（`green/test-linux-2.log` 与 `gate/lin-1..3`），这 3 份串口记录的 od 块里都没有外来的行；换成按偏移读的解析后又跑了 2 次，都没再出现。

### RK3588

2 次上电，都在 `572f1e4e` 上（`board/sum`）。跑完后板子恢复到原来的启动文件，备份核对一致后删除。

| 项目 | 次数 | 结果 |
|---|---|---|
| 裸机 undef 场景（hypervisor `36eb0066`，`svm-undef` `143fafdd`，16577 字节，`.bss` 全零地放在镜像里） | 1 | 通过：期望的 37 行全部出现，0 条 `CHECK FAILED`，`SVM HVC: done`；第 4–15 步都有效。vCPU0 计数 SYS 3、DABT 3017（MMIO 3013 + 4 次 Stage-2 fault）、IABT 1、HVC 1、OTHER 2 |
| Linux 回归（`hv-boot-linux.py`，linux_smmu，hypervisor `6db22122`，initramfs `36d53ff8`） | 1 | 通过：rc=0，VM2、回收、PMU、外部 abort 各步的标记都出现；3 行 Stage-2 fault 都来自外部 abort 那一步，没有 IOMMU、SError 或卡住的行 |

- 第 13–15 步用的 IBRD（`0xFEB50024`）和 vUART 在同一页，这页被陷入并由 EL2 模拟，值只存在 `vuart.c` 的状态里，不会到达物理的 8250。
- 上一片“裸机场景只能部分使用”的问题没有了：计数器现在从镜像里的零开始。
- 转发的窄访问（mmio_fwd 双 SVM 场景）没有在板上跑。

## 已知缺口

- **大端 guest 不支持**：hypervisor 从来不看 SCTLR_EL1.EE/E0E，大端 guest 的 MMIO 数据会是字节反序的，修复前后都一样。代码注释写明只支持小端。
- **vUART、vwdt 自己不按宽度处理**：guest 看到的值由公共截断保证；如果以后有别的调用方绕过 `data_abort_mmio.c` 直接调它们，就要自己截断。
- **转发的窄访问没有在板上跑过**：只在 QEMU 的 mmio_fwd 双 SVM 场景里验证，板上的两次上电不包括它。板上 Linux 回归里 VM2 的 virtio 走的也是转发完成这条路，但都是定宽的无符号访问。
