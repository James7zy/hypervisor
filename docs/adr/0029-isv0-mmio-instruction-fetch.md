# Emulate ISV=0 MMIO accesses by fetching and decoding the faulting instruction

> **Status:** Accepted。**Milestone:** HV-023a（2026-11-27）。修订
> [ADR-0006](0006-mmio-trap-and-emulate-bus.md) 的 ISV=0 处置。
> **2026-12-03（HV-038）:** 决定 5 已被取代。EL2 不再恒等映射 guest RAM，取指改为在本 pCPU 的临时窗口里读
> （`cpu_arch_map_ram`），读完就 unmap。见 [ADR-0017](0017-el2-hardening-before-scheduler-and-passthrough-milestone.md) 的修订。

## 背景

ADR-0006 把「只接受 ESR.ISS.ISV=1」定为 MMIO bus 的硬依赖，ISV=0 一律 fail-stop；
它同时写明，若 guest 真的发出这类访问，ISV=0 分支就必须长出真正的指令解码器。

HV-024 已交付纯解码器 `insn_decode()`（GPR writeback 单寄存器 + LDP/STP/LDPSW）。
生产入口仍会在下列**合法**指令上 park vCPU：

- 带 pre/post-index 的单寄存器 load/store；
- 所有 `LDP/STP/LDPSW`，包括无写回的 offset 形式（QEMU 的 pair 翻译不产生 syndrome）。

guest 不能因为编译器选了 writeback 寻址就被杀掉。本 ADR 决定补上取指与解码接入，
但仍只做**本地设备模拟**：`io_req` 共享页与 Service VM 转发属 HV-025。

## Decision

1. **ISV=0 的 Stage-2 translation fault 走取指路径**：
   `EC=0x24`、translation fault、IPA 有效、非 S1PTW、非 cache maintenance 时，
   用 `AT S12E1R` 在 EL2 翻译 `ELR_EL2`（guest Stage-1 + 该 VM 的 Stage-2），
   经 EL2 的显式恒等映射读 4 字节指令字，交给 `insn_decode()`。PAR 给出的 PA 必须
   落在当前 VM 的 `[ram_pa, ram_pa + mem_size)` 内；否则直接解引用会触发 EL2 自己的
   translation fault（`panic_vector`），而不是 park vCPU。
2. **两个地址域分开校验与 dispatch**：GPR 与 `FAR_EL2` 是 **VA**，`HPFAR_EL2`+offset
   是 **IPA**。先要求 `far_valid && FAR == first_va`（`first_va = post ? Rn :
   Rn + offset`）；不等即拒绝。总线地址用 fault IPA，pair 第二元素为
   `IPA + size`；基址写回留在 VA 域。
3. **逐元素走现有 MMIO bus**：单寄存器 1 次；pair 在 `IPA` 与 `IPA + size` 各 1 次
   （LDPSW size=4）。全部成功后才提交 Rt/Rt2、基址写回与 `ELR += 4`。单访问与 pair
   都不得跨 4 KB Stage-1 页；跨页时第二元素的 IPA 需要另一次翻译，直接 park。
4. **失败即停，不猜**：取指失败、PA 越界、解码拒绝、WnR 矛盾、地址（FAR/VA）不一致、
   跨页、EL0t/EL1t 的 `Rn=31`（帧里没有 SP_EL0）、设备未注册或 handler 失败，全部
   返回 -1，由调用方 `data_abort_report()` + park（ADR-0007）。
5. **EL2 Stage-1 显式映射 guest RAM**：`L1[2]=0x80000000`、`L1[3]=0xC0000000`
   两段 1 GB，Normal WB、ISH、AF、**XN**。EL2 仍不执行 guest 代码，只有取指路径
   会读 guest PA；这是 [el2-stage1.md](../reference/arm/el2-stage1.md) 预留的
   「哪天需要就显式加表项」。`L1[3]` 由 dual-VM 的 VM1 场景正向覆盖。
6. **只做本地模拟**：命中已注册设备区才处理；未命中仍 park，不注入 guest fault，
   不填 `io_req`。

```mermaid
sequenceDiagram
    autonumber
    participant G as Guest EL1/EL0
    participant V as el1_sync_handler
    participant M as mmio_handle_data_abort
    participant F as guest_insn_fetch
    participant B as MMIO bus
    participant H as Device handler

    G->>V: 访问未映射 IPA<br/>ESR.EC=0x24, ISV=0, translation
    V->>M: mmio_handle_data_abort(regs, fault)
    M->>F: fetch(ELR_EL2)
    F->>F: AT S12E1R → PAR_EL1 → PA → 读 4 字节
    F-->>M: 指令字
    M->>M: insn_decode + WnR 校验
    M->>M: FAR(VA) == Rn+offset ?
    alt 一致（VA 域）
        loop 1 或 2 个元素
            M->>B: dispatch(fault IPA + i*size, ...)
            B->>H: handler()
            H-->>M: read data / status
        end
        M->>M: 回填 Rt/Rt2、写回（VA 域）、ELR+4
        M-->>V: 0
    else 不一致 / 取指或解码失败 / 设备失败
        M-->>V: -1
        V->>V: report + park vCPU
    end
```

## Considered Options

- **保留 ISV=0 fail-stop** — 拒绝：合法指令不应杀死 vCPU；ADR-0006 已预告需要解码器。
- **取指 + 解码 + 本地 bus（chosen）** — 复用 HV-024 纯解码器与既有 bus，改动集中在
  abort 入口；host 可测寄存器语义，QEMU 可测真实 AT 路径。
- **软件走 guest Stage-1/Stage-2 页表** — 拒绝：`AT S12E1R` 由硬件完成同样翻译
  （Xen `gva_to_ma_par()` 先例），软件走表只会重复 MMU 的边界处理。
- **临时映射指令页再撤销** — 拒绝：静态 1 GB L1 表已存在，加两项常驻映射比运行时
  改表/刷 TLB 简单，且失败模式良性（错误立刻 fault，不会静默读错地址）。
- **在 trap handler 里重新从指令提取地址** — 拒绝：与解码器重复，且 offset 形式的
  地址/写回语义已经由 `insn_access` 表达。

## Consequences

- ADR-0006 的「ISV=0 不支持」条款被本 ADR 取代；bus 的 `struct mmio_access` 契约不变，
  现有设备 handler 无需修改。
- EL2 Stage-1 首次出现 guest RAM 映射。新增板级 RAM backing（新 PA 段）必须同时加
  L1 表项；取指路径另有 `ram_pa`/`mem_size` 边界检查，越界时 park 而非解引用。
  `L1[3]` 由 dual-VM 的 VM1 场景正向覆盖；`L1[2]` 与 guest Stage-1 MMU 开启时的
  非恒等 VA 尚未由 QEMU 覆盖，只有 host 用例覆盖逻辑，列入验证缺口。
- ISV=1 路径不变；只有 ISV=0 的多一次 AT + 一次内存读，频率取决于 guest 指令选择。
- 已知缺口（本 ADR 接受，非 bug）：pair 第二元素 fault（第一元素可能已执行，重放
  store 会重复写设备）、跨 4 KB Stage-1 页或跨设备/RAM 边界的 pair、execute-only 的
  guest Stage-1 指令页、EL0t/EL1t 的 `Rn=31`（帧里没有 SP_EL0），都 park。
  `io_req`/Service VM 转发与 guest fault 注入留给 HV-025。
- QEMU TCG 的 `ARMMMUIdx_E10_1` 已验证；真机（RK3588）的 AT 语义按 ARM ARM，M15
  真机阶段复核。
