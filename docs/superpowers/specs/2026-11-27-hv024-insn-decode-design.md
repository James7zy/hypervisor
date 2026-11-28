# HV-024：AArch64 load/store 指令解码（ISV=0 形式）

> **Status:** 设计（关卡①）。日期 2026-11-27。范围锁：单切片、一个会话。
> Linear [H-150](https://linear.app/jamestam/issue/H-150)。本片只交付纯解码模块与
> host 验收；生产接入（取指令、MMIO 转发）归 HV-023，不在本片。

## 背景与事实

`mmio_handle_data_abort()` 今天只走 `ESR_EL2.ISS.ISV=1` 的硬件 syndrome（SAS/SRT/WnR）。
ARM ARM（DDI0487，ESR_EL2.ISS 的 ISV 描述）规定：阶段 2 abort 中，AArch64 **单通用
寄存器、无 writeback、非 exclusive** 的 load/store 才置 ISV=1；下列形式 ISV=0，当前
代码无法取得宽度/目标寄存器：

- 带 writeback 的单寄存器 load/store（pre/post-index）。
- Load/Store pair（`LDP/STP/LDPSW`）。
- SIMD/FP、Exclusive/Atomic、cache maintenance、MOPS/MTE 等。

本片只补前两类中**通用寄存器**的纯解码，为 HV-023 的 MMIO trap 框架提供输入。

## 非目标

- 不取指令、不做 guest VA→IPA 翻译、不改 `mmio_handle_data_abort` 或 MMIO bus。
- 不解码 SIMD/FP（V=1）、Exclusive/Atomic、cache 维护、MOPS/MTE、寄存器偏移形式
  （后者 ISV=1，不属于本缺口）。
- 不从指令重算访问地址：fault IPA 由 abort snapshot 提供，是权威值；解码器只给
  宽度、符号扩展、目标寄存器、pair 与写回偏移。
- 不新增 hypercall/ABI、不改现有 SVM 用例期望。

## 接口

```c
/* include/insn_decode.h（arch-neutral，host 可编译） */
struct insn_access {
    bool valid;
    bool is_write;
    bool pair;          /* LDP/STP */
    bool sign_extend;   /* LDPSW / LDRS* */
    bool post_index;    /* writeback after access; 否则 pre-index */
    u8   size;          /* 每寄存器访问字节数 1/2/4/8 */
    u8   reg_size;      /* 目标/源寄存器宽度：4 (Wt) / 8 (Xt) */
    u8   rt, rt2;       /* rt2 仅 pair 有效 */
    s32  wb_imm;        /* 写回偏移（已按访问宽度缩放） */
};

/* 解码失败（不在支持集/编码非法/WnR 与指令矛盾）返回 false。 */
bool insn_decode(u32 esr, u32 insn, struct insn_access *out);
```

`esr` 只用于 `WnR` 交叉校验：指令解出的读写方向必须与 abort 的 `WnR` 一致，否则拒绝，
避免把写访问回填成读。

## 支持的编码（依据：ARM ARM 指令编码 + Linux v6.12 的 AArch64 掩码）

单寄存器 pre/post-index（GPR，V=0）：

| 形式 | mask | value |
|---|---|---|
| STR pre | `0x3fe00c00` | `0x38000c00` |
| LDR pre | `0x3fe00c00` | `0x38400c00` |
| STR post | `0x3fe00c00` | `0x38000400` |
| LDR post | `0x3fe00c00` | `0x38400400` |

字段：`size[31:30]`；`opc[23:22]`：`00` store，`01` 零扩展 load，`10` 符号扩展到 Xt
（size 00/01/10，size=11 保留），`11` 符号扩展到 Wt（size 00/01，size 10/11 拒绝）；
`imm9[20:12]`；`idx[11:10]`：`01` post、`11` pre。零扩展/符号扩展负载的 `reg_size`
分别为 Wt/Xt；`sign_extend` 与 `reg_size` 共同决定回填时的扩展宽度。

Pair（GPR，V=0）：

| 形式 | mask | value |
|---|---|---|
| STP offset | `0x7fc00000` | `0x29000000` |
| LDP offset | `0x7fc00000` | `0x29400000` |
| STP post | `0x7fc00000` | `0x28800000` |
| LDP post | `0x7fc00000` | `0x28c00000` |
| STP pre | `0x7fc00000` | `0x29800000` |
| LDP pre | `0x7fc00000` | `0x29c00000` |

字段：`opc[31:30]`：`00` 32-bit、`01` LDPSW、`10` 64-bit（`11` 为 SIMD/FP，拒绝）；
`idx[24:23]`：`01` post、`10` offset、`11` pre；`L[22]`；`imm7[21:15]`
（32-bit 与 LDPSW 按 4 缩放、64-bit 按 8 缩放）；`Rt2[14:10]`；`Rn[9:5]`；`Rt[4:0]`。
offset 形式 `wb_imm=0`。LDPSW 的 `size=4`（每个 32 位元素）、`reg_size=8`（写 Xt）、
`sign_extend=true`。

## 验证（Delivery Loop 分级 TDD）

- 严格 RED-GREEN：`tests/host/insn_decode_test.c` 先失败（RED commit），再实现（GREEN commit）。
- 表驱动覆盖：pair 三种索引 × 32/64、LDPSW（含 pre/post 非零立即数与真实汇编字）、
  单寄存器 pre/post × B/H/W/X、LDRSB/LDRSH 的 Xt 与 Wt 两种目标、LDRSW Xt、
  SIMD/FP 拒绝、真实 unsigned-offset/寄存器偏移拒绝、Exclusive 拒绝、STGP 拒绝、
  非法编码拒绝、WnR 矛盾拒绝、`rt/rt2=31` 保留、`valid` 字段与 NULL 输出。
- gate：`make host-test`（新增测试）＋ `make test`（无生产接线，回归不变）。
- 不含 QEMU 专用场景：解码器无生产调用者，硬件行为由 HV-023 接入时验证。

```mermaid
classDiagram
    class insn_access {
        bool valid
        bool is_write
        bool pair
        bool sign_extend
        bool post_index
        u8 size
        u8 rt
        u8 rt2
        s32 wb_imm
    }
    class decoder {
        insn_decode(esr, insn, out)
    }
    decoder --> insn_access : fills
    note for decoder "HV-023 consumes the descriptor;\nthis slice has no production caller"
```
