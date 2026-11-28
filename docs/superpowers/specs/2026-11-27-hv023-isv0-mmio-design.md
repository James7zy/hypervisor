# HV-023a：ISV=0 MMIO 本地模拟（取指与解码接入）

> **Status:** 设计（关卡①）。日期 2026-11-27。范围锁：单切片、一个会话。
> Linear [H-149](https://linear.app/jamestam/issue/H-149/hv-023-mmio-trap-框架)。
> 本片只做**本地 MMIO bus 模拟**；`io_req` 共享页与 Service VM 转发归 HV-025，
> 未命中设备区的 guest fault 注入也不在本片。

## 背景与事实

`mmio_handle_data_abort()` 当前只接受 `ESR_EL2.ISS.ISV=1` 的硬件 syndrome
（SAS/SRT/WnR）。ARM ARM（DDI0487，ESR_EL2.ISS.ISV）规定，阶段 2 Data Abort 中
只有**单通用寄存器、无 writeback、非 exclusive/atomic** 的 load/store 才置 ISV=1；
下列合法形式置 ISV=0，当前路径会 `return -1`、打印 fault 并 park vCPU：

- 带 writeback 的单寄存器 load/store（pre/post-index）。
- 所有 `LDP/STP/LDPSW`（含 offset 形式；QEMU `translate-a64.c` 的 pair 路径不写
  syndrome，因此 ISV=0）。
- SIMD/FP、Exclusive/Atomic、cache maintenance、MOPS/MTE 等（不在本片范围）。

ADR-0006 当初明确拒绝“取指解码”，理由是 M3.x 的 guest（Linux GIC/virtio）只发
ISV=1 的简单访问；并写明“若这种访问真的出现，ISV=0 分支必须长出真正的指令解码器”。
HV-024 已交付纯解码器 `insn_decode()`，本片把解码器接到生产入口，并补上取指所需的
EL2 映射。决策记录见 [ADR-0029](../../adr/0029-isv0-mmio-instruction-fetch.md)。

取指的关键事实：

- Stage-2 Data Abort 时 `ELR_EL2` 指向 faulting 指令（guest VA，可能是 EL0 或 EL1）。
- `AT S12E1R` 在 EL2 使用 guest 的 EL1&0 翻译体系（TTBR0/TTBR1/TCR_EL1）加
  Stage-2（VTTBR_EL2/VTCR_EL2），结果写入 `PAR_EL1`；Xen 的 `gva_to_ma_par()`
  是同一用法。
- `PAR_EL1` 给出 PA 后，EL2 仍需自己的 Stage-1 映射才能读该 PA。
  [el2-stage1.md](../../reference/arm/el2-stage1.md) 明确记录：guest RAM
  “故意不映射……哪天需要，就该显式加表项”。本片就是“哪天”。

## 目标

1. Stage-2 translation fault、`ISV=0`、IPA 有效时：取指、解码、按元素走 MMIO bus，
   更新目标/基址寄存器与 ELR。
2. 覆盖 HV-024 解码器支持的通用寄存器形式：单寄存器 pre/post-index
   （B/H/W/X、零扩展/符号扩展）、`LDP/STP/LDPSW` 的 pre/post/offset。
3. 用 faulting VA（FAR）与解码出的首个访问地址交叉校验；不一致即拒绝，绝不猜地址。
   总线 dispatch 用 fault IPA，GPR/写回留在 VA 域。
4. 为取指显式增加 guest RAM 的 EL2 Stage-1 恒等映射（两段 1 GB，XN）。
5. host 测试覆盖寄存器语义、VA/IPA 分离与失败路径；QEMU SVM 场景覆盖真实取指与
   设备回填（含 VM1 的 L1[3] 映射）。

## 非目标

- 不实现 `io_req` 共享页、Service VM 转发、未命中设备区的 guest fault 注入（HV-025）。
- 不解码 SIMD/FP、Exclusive/Atomic、cache maintenance、MOPS/MTE。
- 不处理 unsigned-offset / register-offset 单寄存器形式（它们 ISV=1，走原路径）。
- 不处理 Stage-2 permission / access-flag fault（只处理 translation fault）。
- 不处理 pair 中**第二个元素**才 fault 的情形：此时第一个元素可能已执行，重放 store
  会重复写设备；本片选择 park，不静默重放。
- 不处理 execute-only 的 guest Stage-1 指令页（`AT S12E1R` 的 read 翻译可能失败）；
  失败即 park。
- 不改设备 handler、不改 hypercall ABI、不新增设备。

## 决策

### 1. 取指：AT S12E1R + 显式 EL2 映射

```mermaid
sequenceDiagram
    autonumber
    participant G as Guest EL1/EL0
    participant V as el1_sync_handler
    participant M as mmio_handle_data_abort
    participant F as guest_insn_fetch
    participant MMU as EL2 MMU / AT
    participant B as MMIO bus
    participant H as Device handler

    G->>V: load/store 到未映射 IPA<br/>ESR.EC=0x24, ISV=0, translation fault
    V->>M: mmio_handle_data_abort(regs, fault)
    M->>F: fetch(ELR_EL2)
    F->>MMU: AT S12E1R, ELR_EL2
    MMU-->>F: PAR_EL1 = PA（失败则 F=1）
    F->>F: 经 EL2 恒等映射读 4 字节
    F-->>M: 指令字
    M->>M: insn_decode(ESR, insn) + WnR 交叉校验
    M->>M: FAR == first_va？（dispatch 用 fault IPA）
    alt 一致
        loop 每个元素（单条 1 个；pair 2 个）
            M->>B: dispatch(fault IPA + i*size, ...)
            B->>H: handler(struct mmio_access)
            H-->>B: read data / status
            B-->>M: status
        end
        M->>M: 回填 Rt/Rt2、基址 writeback（VA 域）、ELR += 4
        M-->>V: 0
    else 取指/解码/地址校验/设备失败
        M-->>V: -1
        V->>V: data_abort_report + park vCPU（ADR-0007）
    end
```

`guest_insn_fetch()` 放在 `arch/arm64/vmexit/data_abort.c`（已有 `mrs` 内联汇编的
arch 文件），保存/恢复 `PAR_EL1`（guest 的 PAR 是 EL1 状态，不能顺手破坏）。PAR 给出
的 PA 必须落在当前 VM 的 `[ram_pa, ram_pa + mem_size)` 内；否则该 PA 可能不在 EL2
自己的映射里，直接解引用会触发 EL2 的取指/数据 fault（`panic_vector`），而不是 park
vCPU。host 测试用测试内定义的同名函数替代，从而在原文件上测完整集成路径。

EL2 Stage-1 增加两项（仅取指读，不执行）：

| L1 项 | 范围 | 属性 |
|---|---|---|
| `l1_table[2]` | `0x80000000–0xBFFFFFFF` | Normal WB、ISH、AF、XN |
| `l1_table[3]` | `0xC0000000–0xFFFFFFFF` | Normal WB、ISH、AF、XN |

它们覆盖 QEMU 两个 VM 的 RAM backing（`BOARD_LINUX_RAM_PA=0x80000000`、
`BOARD_LINUX2_RAM_PA=0xC0000000`）。EL2 仍不执行 guest 代码；仍然只有显式取指路径
会读 guest PA。

### 2. 解码器 API 补齐：`offset` 与 `writeback`

HV-024 的 `wb_imm` 对 offset 形式被置 0，因为当时只把它当“写回量”。生产接入需要
**首个访问地址**：offset pair 的地址是 `Rn + imm`，且**没有写回**。原字段无法同时
表达“地址偏移”和“是否写回”，因此：

```c
struct insn_access {
    ...
    bool post_index;   /* writeback 发生在访问之后；否则 pre-index */
    bool writeback;    /* pair offset 形式为 false；单寄存器恒 true */
    ...
    s32 offset;        /* Rn 到首个访问地址的有符号字节偏移；写回时同值 */
};
```

这是对 HV-024 纯解码器的字段补充与更正，语义由本片 host 测试固定。

### 3. 寄存器应用语义

地址分两个域：GPR 与 `FAR_EL2` 是 **VA**，`HPFAR_EL2`+offset 是 **IPA**。非恒等
Stage-1 映射下二者不同（Linux 的 ioremap VA 就是典型）。设 `base = Rn`（`Rn=31`
且 PSTATE 为 EL1h 时读 `SP_EL1`），`first_va` 为首个访问地址：

| 索引形式 | `first_va` | 写回（VA 域） |
|---|---|---|
| post | `base` | `Rn = base + offset` |
| pre | `base + offset` | `Rn = first_va` |
| offset（仅 pair） | `base + offset` | 无 |

- **校验用 FAR，dispatch 用 IPA**：先要求 `far_valid && FAR == first_va`；不等即拒绝
  （覆盖 pair 第二元素 fault、陈旧 ESR、解码错）。总线地址是 `info.ipa`，pair 第二
  元素为 `info.ipa + size`。
- **pair 与单访问不得跨 4 KB Stage-1 页**：只有同一页内 IPA 偏移才与 VA 偏移一致；
  跨页时第二个元素的 IPA 需要另一次翻译，直接 park。
- 单条：1 次 dispatch；pair：在 `info.ipa` 与 `info.ipa + size` 各一次（LDPSW 的
  size=4）。
- 目标寄存器 `Rt/Rt2 = 31` 为 XZR：store 源数据取 0，load 结果丢弃。
- load 扩展：先按 `size` 截取设备返回值；`sign_extend` 时按 `size` 符号扩展到
  `reg_size` 宽度，`reg_size=4` 的结果再零扩展到 64 位写入 GPR。
- store 源数据与现有 ISV=1 路径一致：直接传 GPR 原值，由设备按 `size` 取低字节。
- **Rn=31 只支持 EL1h**：异常帧只保存 `SP_EL1`；EL0t/EL1t 的 `SP_EL0` 不在帧内，
  此时 fail-closed，不写错栈指针。
- 所有 dispatch 成功后才提交 load 结果与基址写回；任一失败返回 -1，寄存器不变。
  已发生的设备写副作用无法回滚，guest 会 park（fail-closed，ADR-0007）。

### 4. 失败即停

取指失败、解码拒绝、WnR 与指令矛盾、地址校验不一致、设备未注册或 handler 失败：
全部 `return -1`，沿用现有 `data_abort_report()` + `park_current_vcpu()`。不注入
guest fault，不猜地址，不产生部分寄存器提交。

## 同步清单

- `hypervisor/include/insn_decode.h`：`offset`/`writeback` 字段与注释。
- `hypervisor/common/io/insn_decode.c`：pair 填充 `offset` 与 `writeback`。
- `hypervisor/arch/arm64/vmexit/data_abort.h`：`abort_info.isv`、
  `guest_insn_fetch()` 原型。
- `hypervisor/arch/arm64/vmexit/data_abort.c`：`guest_insn_fetch()` 实现。
- `hypervisor/arch/arm64/vmexit/data_abort_mmio.c`：ISV=0 分支与寄存器应用。
- `hypervisor/arch/arm64/mmu/el2_mmu.c`：guest RAM 两项 L1 映射。
- `tests/host/data_abort_test.c`：取指 stub + ISV=0 行为用例。
- `tests/host/insn_decode_test.c`：`offset`/`writeback` 断言。
- `tests/svm/cases/mmio_isv0.c`、`tests/svm/expect/mmio_isv0.txt`、`Makefile`：
  QEMU 场景 `test-qemu-mmio-isv0`，并入 `make test`。
- `docs/adr/0029-isv0-mmio-instruction-fetch.md`、ADR-0006 修订说明、ADR 索引。
- `docs/reference/arm/el2-stage1.md`：L1[2]/L1[3] 与取指用途。
- spec/plan/report/devlog。

## 验证（Delivery Loop 分级 TDD）

- **Host RED→GREEN**：`tests/host/data_abort_test.c` 先新增 ISV=0 用例（RED：旧路径
  返回 -1），再实现（GREEN）。覆盖：
  - post/pre-index 单寄存器 store/load 的地址、宽度、方向、数据与写回；
  - pair store/load（pre/post/offset）的两个地址与 `Rt/Rt2`；
  - offset pair 不写回；
  - **VA ≠ IPA**：Linux 风格高位 VA → UART IPA，校验用 FAR、dispatch 用 IPA、写回留
    在 VA 域；
  - `Rt=31`、`Rn=31`（EL1h 的 SP）；EL0t 的 `Rn=31` 拒绝；
  - LDPSW / LDRSW / LDRSH-Wt 的符号扩展；B/H 零扩展与 store；
  - FAR 与 `first_va` 不一致、跨 4 KB 页、取指失败、解码拒绝、WnR 矛盾、pair 第二
    元素 dispatch 失败 → 拒绝且寄存器不变。
- **QEMU 场景**：
  - `make test-qemu-mmio-isv0`：单 VM，SVM guest 对 vuart 的 IFLS/IMSC 发起
    post/pre-index 单寄存器访问、pair pre/post/offset 访问与 LDPSW，检查写回值和回读值。
  - `make test-qemu-mmio-isv0-vm1`：dual profile，ISV=0 用例作为 VM1 运行，其 SVM RAM
    在 PA `0xC0200000`，因此取指必须经过 EL2 的 `L1[3]` 映射；VM0 只负责延长运行。
- **回归门禁**：`make host-test`、`make test`（含新目标）、`make test-linux`。
- 独立测试专家从待验 commit 复跑上述门禁，并核对 EL2 映射的 XN/属性。

## 风险与已知缺口

- EL2 首次映射 guest RAM：只做取指读、XN，但这是新的 EL2 地址空间能力。`L1[3]` 由
  dual VM1 场景正向覆盖；`L1[2]`（VM0 的 PA `0x80000000`）与 guest Stage-1 MMU 开启
  时的非恒等 VA 尚未由 QEMU 覆盖，只有 host 用例覆盖逻辑。Linux gate 只走 ISV=1，
  不能替代该观察。
- `AT S12E1R` 依赖 QEMU TCG 的 `ARMMMUIdx_E10_1` 实现；真机语义按 ARM ARM，QEMU
  未覆盖的组合（如 execute-only Stage-1 页）会 park。
- pair 第二元素 fault、跨 4 KB Stage-1 页或跨设备/RAM 边界的 pair 会 park；设备区
  边界的 pair 不在本片验收范围。
- `io_req` 转发与 guest fault 注入未做，H-149 本片后仍保持 In Progress。
