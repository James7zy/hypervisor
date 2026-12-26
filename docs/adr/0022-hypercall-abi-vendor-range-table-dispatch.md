# Hypercall ABI：SMCCC vendor 号段、表分发、身份只来自 vCPU

> **Status:** Accepted. **Milestone:** H1 / HV-005（2026-11-08）。
> **修订（2026-12-01）**：[ADR-0034](0034-arch-neutral-hypercall-abi.md) 把 SMCCC vendor 号段移进
> arm64（线上值不变），通用层只认调用号 `HC_NR(module, index)`；表驱动分发与角色模型不变。
> **修订（2026-12-03，H-244）**：`0x87` 不是 SMCCC 的厂商 hypervisor 段；arm64 线上值改为 `0x86000000 | nr`，见文末。

## 背景

在 HV-005 之前，guest 与 hypervisor 之间只有三样东西：PSCI 的 `smc/hvc 0x84/0xC4` 分支、
两个 SMCCC base 探测、以及一个只为测试存在的 ad-hoc 分支 `HC_GUEST_DONE`。要新加一个调用，
就得往 `handle_hvc()` 里塞 `if`；"谁能调谁"没有任何表达位置。

但同时有三条约束把它按住：

1. **没有消费者就不该造框架**（ponytail）：DM/HSM 还没落地，所以本片只发两个调用
   （`HC_VERSION`、`HC_VM_QUERY`），表只有两项。
2. **不能和既有 ABI 混在一起**：PSCI 是固件代理（`0x84/0xC4` 调用约定），SMCCC base
   是能力探测（`0x80000000` 段），hypercall 是 hypervisor 服务——三者的返回语义不同，
   混在一个 `switch` 里迟早出事。
3. **身份不能来自参数**：hypercall 是特权面，guest 自报"我是 Service VM"必须无效。

## Decision

1. **号段**：hypercall 用 SMCCC **vendor 服务范围** `0x87000000+`（DEN 0028 B；号段有误，已由文末 H-244 修订改为 `0x86000000`），
   编码 `id = base + (module << 8) + index`。已发布的 `HC_GUEST_DONE = 0x87000001`
   **值不变**；本片新增 `HC_VERSION = 0x87000000`、`HC_VM_QUERY = 0x87000100`。
   PSCI 与 SMCCC base 的既有分支顺序与行为不动。
2. **身份**：调用者是 `current_vcpu()->owner`，由 arch 在陷入点取，generic 只拿到指针；
   **任何从 `x1..x5` 取身份的写法都是 bug**。
3. **权限**：表项带 `roles` 位掩码（`HC_ROLE_ANY` / `HC_ROLE_SERVICE`）。当"能否调用"
   依赖参数而不是调用者类别时（今天的例子：`HC_VM_QUERY` 查自己 vs 查他人），检查放在
   处理函数里，并在注释里写明为什么不能放进表项。
4. **返回**：`x0 = 0` 成功、`x0 = 负 errno`（`HC_EINVAL/EPERM/ENOSYS/ENODEV`）；成功时
   需要回传的值放 `x1`。未知 id → `HC_ENOSYS`，不打印、不静默成功。
5. **落点**：分发在 generic（`common/hypercall/hypercall.c`），arch 只把 `arch_regs`
   摊成 `u64` 调 `hypercall_dispatch()`。因此 host 可测，第二个架构（x86 VMCALL）只换入口。
6. **兼容**：id **只增不改**；未使用的参数忽略不校验；返回字只能**追加高位**，已有位不动。

```mermaid
classDiagram
    class arch_regs {
        +u64 x[31]
        +u64 elr_el2
        +u64 spsr_el2
    }
    class vmexit_c {
        +handle_hvc(arch_regs*)
        «arch/arm64, EC=0x16»
    }
    class hypercall_dispatch {
        +dispatch(vm* caller, u32 id, u64 a1, u64 a2, u64* ret) s64
        «generic, host-testable»
    }
    class hypercall_table {
        id: u32
        roles: u8
        fn(caller, a1, a2, ret): s64
    }
    class vm {
        +u32 id
        +vcpu[VCPUS_PER_VM]
    }
    vmexit_c --> hypercall_dispatch : 「摊参数」
    hypercall_dispatch --> hypercall_table : 线性扫描
    vmexit_c ..> vm : 「caller = current_vcpu()->owner」
    hypercall_table --> vm : 只读查询
```

## Considered Options

- **ACRN 风格的表分发 + 号段编码（选中）** —— ACRN `BASE_HC_ID(module, id)` 与
  `struct hc_dispatch` 的形态已在多架构代码里验证过；表让"新增调用"变成加一行。
- **连续 syscall 号（0、1、2…）** —— 否决：会和 SMCCC base / PSCI 号段撞车，且
  guest 侧无法从编号判断归属，调试时多一次查表。
- **分发写在 arch（`vmexit.c` 的 switch）** —— 否决：host 测不到；x86 侧要复制一份；
  `check-arch-boundary` 的精神是 arch 只做机制。
- **身份从参数取（`x1 = caller vmid`）** —— 否决：等于把权限交给被审查方。
- **参数用结构体指针 + `copy_from_gpa`（ACRN 的 `hcall_create_vm` 形态）** —— 延后：
  第一个需要它的调用（VM 创建）出现时再加，不提前给所有调用套一层内存拷贝。

## Consequences

- **ABI 版本 0.1，只有测试消费者**（2026-12-01 起由 [[0035-abi-v1-freeze]] 取代：v1 冻结，同一 major 内只追加）：id 与错误码承诺"只增不改"，但 minor 兼容不承诺；
  等 DM 接上后再谈稳定。**只支持 32 位调用约定的 `0x87` 号段**：SMCCC 64 位私有段
  （`0xC7000000+`）落到 unknown HVC → `SMCCC_NOT_SUPPORTED`；id 在 arch 入口按 `u32`
  截断（与 SMCCC 一致），要 64 位 id 必须改入口。
- **返回字会长期被追加**：HV-004 的 VM 级状态、PAUSE 位等只能加新位，不能重排；
  改编码等同于 ABI break。
- **"查自己"类检查散在处理函数里**：这是设计允许的两个位置之一（另一个是表项 roles），
  代码审阅时要盯住这一点。
- **Service VM 判据暂时是 `id == 0`**：出现第二个 service 类 VM 时，role 必须提到
  `vm_config` 并让 `vm_is_service()` 读配置——`vm_is_service()` 是唯一的判断入口，
  届时只改它一处。
- **x86 复用同一张表**：新增调用不需要第二份实现，只需要 VMCALL 入口把参数摊开。
- **`HC_VM_QUERY` 会泄露 VM 个数**：`HC_EPERM` 与 `HC_ENODEV` 的差别让 guest 能探出
  "哪些 vmid 存在"（本片的 test-guest 正是用它自识别）。泄露面仅此；若将来要收紧，须同时
  换掉自识别协议。
- **`HC_GUEST_DONE` 没有权限门**：任意 VM 可调，后果是该 vCPU 自己 park（自伤，不是越权）。
  接真实 guest（HV-004 之后）时必须把它放到测试配置门后，或改成一个受权限管理的调用。
- **`hypercall_dispatch()` 的 `caller` 是前置条件**：只有 arch 入口调用，恒有当前 vCPU；
  不做 NULL 防御（真为 NULL 是入口 bug，应该崩而不是静默）。
>
> **2026-11-29:** 参数宽度从 `x1/x2` 扩展为 `x1..x5`（`const u64 a[5]`），由 arch
> 入口摊平寄存器后传给 generic。身份仍只从 `current_vcpu()->owner` 取，参数数组只
> 承载显式入参；首个 5 参调用是 `HC_VM_MEM_REGION`（HSM-004），其余调用的未用参数
> 忽略不校验。
>
> **2026-12-26:** `HC_VM_MEM_REGION` 的范围约束：post-launched VM 的 MAP、UNMAP、PROTECT 都只能落在 RAM 窗口或 DM 声明的 PCI MMIO 窗口内（此前只约束 MAP）；任何 op 碰到已分配直通功能的内存 BAR（含 MSI-X 页），一律返回 `HC_EINVAL`，不分窗口内外，也不分静态 VM 还是 post-launched VM；OP-TEE 客户端的 `HC_EBUSY` 仍最先判断。返回码沿用已有的 `HC_EINVAL`，没有新增调用号或位域（[spec](../superpowers/specs/2026-12-26-hsm-map-bookkeeping.md)）。

## H-244 修订（2026-12-03）：arm64 线上号段改为厂商 hypervisor 段

上文把 `0x87000000` 称为 SMCCC 的“vendor 服务范围”，这是错的。SMCCC 的 Function ID 第 29:24 位是 owner 号：
`0x87` 的 owner 是 7，不是 hypervisor 的段；**厂商 hypervisor 服务（Vendor Specific Hypervisor Service）是 owner 6，
即 `0x86000000`**（KVM 的厂商调用也在这里）。

1. **arm64 线上值改为 `0x86000000 | nr`**，调用号 `HC_NR(module, index)` 与 v1 契约都不变（ADR-0035 已把线上编码划在契约外）。
   `0x87xxxxxx` 不再是我们的：落到未知 HVC，回 `SMCCC_NOT_SUPPORTED`。旧 HSM 的 VERSION 调用因此失败，拒绝加载，不会错号。
2. **Call UID**：该段的通用查询 `0x8600FF01` 在 x0..x3 回本 hypervisor 的 UUID `a4d543c5-cc61-4cd5-876c-3f8376988e3b`
   （按 KVM 的打包方式：UUID 第 0 字节在 w0 的 7:0 位）。Linux 用同一个查询识别 KVM，得到别的 UID 就不启用 KVM 的服务。
   `0xFF00`–`0xFFFF` 是 SMCCC 的通用查询，不进 hypercall 表（`HC_NR` 的 module `0xFF` 因此保留，只有测试钩子用）：
   除 Call UID 外，Call Count（`0xFF00`，已废弃）、Revision（`0xFF03`）等一律回 `SMCCC_NOT_SUPPORTED`。
3. **PSCI_FEATURES(SMCCC_VERSION) 回 SUCCESS**。Linux 的 `psci_init_smccc` 只在这里说“有”时才读 SMCCC_VERSION，
   否则停在 v1.0，`arm_smccc_1_1_get_conduit()` 为 NONE。打开之后 guest 在启动时多出几个 1.1 探测，回答如下：
   `SMCCC_ARCH_FEATURES` 对 `ARCH_WORKAROUND_1/2/3`、PV time 等一律 NOT_SUPPORTED（与 v1.0 时 Linux 自己得出的结论相同：
   没有固件缓解）；TRNG_VERSION（`0x84000050`）回 NOT_SUPPORTED，不打印；厂商 Call UID 见上。
4. **HSM 加载前检查**：SMCCC 1.1 的 HVC 通道存在，且 Call UID 是本 hypervisor 的，否则 `-ENODEV`。x86 仍无此检查
   （没有 VMMCALL 下的 #UD 以外的保护，`shortcut:` 注释写在 `hsm_init`）。

否决：**只改文档、保留 `0x87`**。在 QEMU 上没有区别，但真机上 EL3 固件或与其他 hypervisor 服务共存时，owner 7 的号码
可能另有主人，guest 也无从识别下面是谁。

已知缺口：`ARCH_WORKAROUND_1/2/3` 回 NOT_SUPPORTED 在真机上意味着 guest 认为没有固件缓解；RK3588（Cortex-A76/A55）
上是否需要由 hypervisor 转发这些调用，随真机 bring-up（XL-007）决定。

> 2026-12-26 补：已分析，本板不需要，回答不变。本板上的 guest Linux 根本不查询 WA1/2/3：A76 有 CSV2，v2 判为不受影响，BHB 按 MIDR 自选循环，排在固件方案之前，v4 用 SSBS；A55 在 v2、v4、BHB 三张安全表里。板上 VM2 的日志也只有 `Spectre-v4`、`Spectre-BHB`。EL2 自己在 A76 的 guest 退出上跑分支历史循环（[spec](../superpowers/specs/2026-12-26-arm-spectre-bhb.md)）。**重开条件**：要支持不看 CSV2、依赖这些回答的 guest（例如旧内核），或者板上的核不在 Linux 的安全表与循环表里时，照 KVM 的表回答（WA1 回 UNAFFECTED，入口已做循环时 WA3 回 SUCCESS）。
