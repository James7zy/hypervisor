# ARM：模拟 MMIO 访问的宽度与符号扩展

状态：完成（2026-12-24，fix `daf70e8a`、test `e45f710a`）。Jira：HV-1。来源：AArch32 EL0 切片 GREEN 的只读调查。
报告：[ARM：模拟 MMIO 的访问宽度与符号扩展](../../reports/2026-12-24-arm-mmio-access-width.md)。

## 问题（读代码所得；RED 之后已在 D 上复现）

- **有符号读**：ISV=1 的读不看 SSE / SF，直接写 `x[srt] = data`。`ldrsb/ldrsh/ldrsw` 拿到零扩展的值。只有 ISV=0 的解码路径做了扩展。
- **窄读**：设备或 DM 返回的值没有按访问宽度截断，多出的位整个进 guest 寄存器。
- **窄写**：1、2 字节的写把整个 64 位寄存器交给设备处理函数和 DM，没有截断；多数处理函数只转成 u32。x86 按宽度截断。

## 要回答

1. 三条在 D 上能否复现，哪些模拟设备（vGICD/R 的字节访问、vuart、PCI 配置空间、virtio-mmio/pci）真的会读到多余的位。
2. 每个 arm64 处理函数对 `acc->size` 的假设；改在公共的一处后有没有依赖旧行为的。
3. KVM 的做法（`kvm_handle_mmio_return`、`vcpu_data_guest_to_host`）。大端 guest 是否支持，不支持则写明。

## 倾向的做法

在进入设备 / 转发之前截断写数据，在写回寄存器之前统一截断并扩展；ISV=1、ISV=0、转发完成三条路径共用 `insn_value` 那段逻辑，不各写一份。

## 验证

QEMU 门禁加 RK3588（最多上电 2 次）。时间盒 1 天。

## 决定（2026-12-24，RED 2b5bbe44 之后）

三条都在 D 上复现（vUART 的 IBRD；mmio_fwd 的转发访问）。现有 Linux guest 用无符号读和定宽写，基本不触发；裸机和其他 OS 会得到错误的值。

- **D1**：写数据在离开寄存器时按访问宽度截断；ISV=1、ISV=0、转发三条路径共用一个函数。
- **D2**：读数据写回寄存器前先截断到访问宽度，再按 SSE / SF 扩展；三条路径共用一个函数，规则同 KVM `kvm_handle_mmio_return`。
- **D3**：`vcpu_arch_io_complete` 移到 data_abort_mmio.c，宽度、符号、步长都取自 `io_esr`，host 测试可直接覆盖。
- **D4**：不放进 common/io/mmio.c。转发不经过它，x86 已在自己的模拟器里截断。
- **D5**：不改 vuart、vwdt 等处理函数；公共截断已保证 guest 看到的值正确。
- **不做**：大端 guest（SCTLR_EL1.EE/E0E 从未支持）。
- **测试镜像**：~~svm.lds、s2perm.lds 把 .bss 放进镜像~~，裸机用例在真机上才有确定的初值。
  > 2026-12-24 补：只改了 `tests/svm/svm.lds`：`.bss` 后面放一个装载的字节（`.bss_fill : { BYTE(0) }`），`objcopy -O binary` 就会把 `.bss` 填成零写进 `.bin`，前面的地址都不变；`COMMON` 也并进 `.bss`。`s2perm.lds` 不用改，它的 probe 页在 `.bss` 之后，本来就把 `.bss` 填进了镜像。

RK3588（最多上电 2 次）：undef 场景第 8–15 步；Linux 全流程回归。转发的窄访问只在 QEMU 验证。

> 2026-12-24 补：2 次上电都通过。undef 场景第 4–15 步都有效（第 4–7 步用的 IPA 在板上同样不由 RAM 支撑），期望的 37 行全部出现。

## 最终做法（2026-12-24）

按 D1–D5 实现，没有偏离；全部改动在 `hypervisor/arch/arm64/vmexit/data_abort_mmio.c`，外加从 `guest/vm.c` 删掉 completion 函数。

- `width_mask(v, size)`：写的值取访问宽度的字节。ISV=1 在取 `x[srt]` 时用，同一个值交给设备或 `mmio_forward`；ISV=0 在 `mmio_handle_insn` 取 `x[rt]`（含 STP 的两个元素）时用。
- `load_value(raw, size, sign, xreg)`：截断、LDRS* 符号扩展、W 寄存器留 32 位。ISV=1 本地读用 ESR 的 SAS/SSE/SF；`insn_value` 只剩一行调用它；`vcpu_arch_io_complete` 用 `io_esr` 的 SAS/SSE/SF。
- 不合常理的 syndrome 不能把值变宽：SF=0 一律 32 位，8 字节访问不做符号扩展。
- `vcpu_arch_io_complete` 移到 `data_abort_mmio.c`，vCPU 不在等待时照旧什么都不做（调用方 `hypercall.c` 在锁内先拒绝了无等待者的完成）。
- 只支持小端 guest，写在 `width_mask` 的注释里。
- 没有引入新的设计模式或抽象层：三条路径共用两个静态函数。

门禁与 RK3588 结果见报告。
