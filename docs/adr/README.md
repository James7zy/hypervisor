# Architecture Decision Records (ADRs)

This directory records the **architecturally significant decisions** made while
building this hypervisor: choices that constrain the structure of the code, are
costly to reverse, or that a future reader (or a future milestone) would
otherwise have to reverse-engineer from the source.

An ADR captures *why* a decision was made and what was rejected — not *how* the
code currently works (that is the code's job) nor *what* a milestone set out to
build (that is the spec's job; see [ADRs vs specs](#adrs-vs-specs)).

## When to write an ADR

Write one when a decision:

- constrains the shape of multiple modules (e.g. the single-`g_vm` model), or
- is a deliberate trade-off with a real alternative that was rejected, or
- is a known shortcut / technical debt a later milestone will revisit, or
- encodes a non-obvious invariant that code alone does not make safe.

Do **not** write an ADR for routine implementation detail, for facts already
obvious from the code, or for something fully covered by a milestone spec.

## Numbering

- Files are named `NNNN-kebab-case-title.md`, zero-padded to four digits,
  allocated sequentially and never reused (`0001-…`, `0002-…`, …).
- `0000` is reserved for this README's conventions; the first real decision is
  `0001`.
- Numbers are immutable once merged. A decision that overturns an earlier one
  gets a **new** number and marks the old one `Superseded` (see below) — we do
  not edit history in place.

## Status vocabulary

Every ADR opens with a one-line status blockquote:

> **Status:** Accepted. **Milestone:** M2.5.

Allowed statuses:

| Status | Meaning |
| --- | --- |
| `Proposed` | Under discussion; not yet reflected in the code. |
| `Accepted` | Decided and in force; the code reflects it. |
| `Superseded by ADR-NNNN` | Replaced by a later decision. Keep the file; add the pointer. |
| `Deprecated` | No longer in force, but not directly replaced (e.g. the constraint was dropped). |

When a milestone is known to be on a collision course with a decision (e.g. SMP
will overturn the single-vCPU model), note it in the ADR's *Consequences* as a
forward reference — but leave the status `Accepted` until the superseding ADR
actually lands.

## Template

Copy [`template.md`](template.md) for a new record. The minimal shape is:

```markdown
# <Imperative one-line decision title>

> **Status:** Accepted. **Milestone:** M<x>.

<2–5 sentences: the forces / problem that made a decision necessary.>

**Decision:** <what we chose, stated plainly.>

## Considered Options

- **<Option>** — rejected/chosen because <reason>.

## Consequences

- <What this makes easier, harder, or constrains downstream.>
```

`0001-vtimer-hardware-forwarding.md` is a good worked example of this shape.

Every ADR should also carry **at least one Mermaid diagram** — a picture is worth
a thousand words. Choose the type that fits the decision: a `sequenceDiagram` for a
flow over time (e.g. 0001, 0006, 0011), a `flowchart`/`graph` for dispatch trees,
address maps or per-device routing (e.g. 0004, 0005, 0007, 0008, 0009), or a
`classDiagram` for struct/object relationships (e.g. 0002, 0003, 0010). The
template carries a placeholder block to fill in.

## ADRs vs specs

This repo also keeps per-milestone design documents under
`docs/superpowers/specs/` and execution plans under `docs/superpowers/plans/`.
They overlap with ADRs but serve different roles:

| Artifact | Scope | Lifetime | Answers |
| --- | --- | --- | --- |
| **Spec** (`specs/`) | One milestone | Snapshot at design time | *What* are we building this milestone, and how? |
| **Plan** (`plans/`) | One milestone | Consumed during execution | In what order do we build it? |
| **ADR** (`adr/`) | One decision, cross-cutting | Living; superseded, not deleted | *Why* is the system shaped this way? |

Rule of thumb: if a decision outlives the milestone that introduced it and
constrains code written in *later* milestones, it belongs in an ADR — even if it
was first described in a spec. ADRs are the durable, indexed source of truth for
"why is it like this"; specs are the source of truth for "what did M<x> do".

## Index

| ADR | Title | Status |
| --- | --- | --- |
| [0001](0001-vtimer-hardware-forwarding.md) | Forward the virtual-timer PPI with `ICH_LR.HW=1` | Accepted (M2.5) |
| [0002](0002-single-global-vm-single-vcpu.md) | Model the guest as a single global VM with a single vCPU | Superseded by [0013](0013-smp-per-cpu-tpidr-guest-driven-bringup.md) (M3.5) |
| [0003](0003-asm-c-vcpu-offset-coupling.md) | Couple assembly to the vCPU layout via hand-maintained offset macros | Accepted (M1) |
| [0004](0004-stage2-static-1gb-block-mapping.md) | Map guest Stage-2 with two static 1 GB block descriptors | Accepted (M1; refined M3.x) |
| [0005](0005-device-passthrough-vs-emulation.md) | Split devices into passthrough (PL011) vs trap-and-emulate (GIC, virtio) | Accepted (M3.0–M3.3) |
| [0006](0006-mmio-trap-and-emulate-bus.md) | Dispatch trapped MMIO through a fixed-size bus keyed on ISV-decoded accesses | Accepted (M3.1) |
| [0007](0007-exception-dispatch-fail-stop.md) | Dispatch EL2 exceptions on `ESR.EC` and fail-stop (park) on anything unhandled | Accepted (M3.1; HVC/PSCI from M1.5) |
| [0008](0008-static-board-config-vs-fdt.md) | Drive the platform from compile-time board constants, not a parsed FDT | Accepted (M3.0; revisited M4) |
| [0009](0009-no-ci-manual-verification.md) | Verify with a three-step manual gate, not an automated test suite | Accepted (M0) |
| [0010](0010-vgic-scope-cpu0-lr0-group1.md) | Scope the vGICv3 to one cpu0 redistributor, one list register, Group 1 | Superseded by [0033](0033-generic-virq-core.md) |
| [0011](0011-virtio-mmio-v2-modern-only.md) | Implement virtio-mmio as modern (VERSION 2) only, no legacy | Accepted (M3.3) |
| [0012](0012-physical-gicv3-ownership.md) | Let the hypervisor own the physical GICv3; the guest sees only a virtual GIC | Accepted (M2.5; extended M3.0/M3.2) |
| [0013](0013-smp-per-cpu-tpidr-guest-driven-bringup.md) | Make EL2 per-CPU via `TPIDR_EL2`, bring secondaries up guest-driven, route IPIs through a kick-SGI | Accepted (M3.5) |
| [0014](0014-multi-vm-static-partition-el2-console.md) | Objectify the VM, statically partition 2 VMs across 4 pCPUs, move the console under EL2 | Accepted (M5) |
| [0015](0015-arch-boundary-core-vs-arch.md) | arch/ 以外的代码只能通过 `*_arch_*` 钩子访问架构层 | Accepted (M11 前置);修订 0003 的偏移宏位置 |
| [0016](0016-acrn-model-roadmap-decisions.md) | 路线图按 ACRN 模型排序:QEMU 优先、调度器紧随多 VM、virtio 后端只写一次 | Accepted (M10–M15 排序);第 2 条与 SMMU 推迟被 0017 修订 |
| [0017](0017-el2-hardening-before-scheduler-and-passthrough-milestone.md) | 先给 EL2 加固再做调度器,并把设备直通单独排成 M16 | Accepted (M11 前置 A/B,M11–M16);修订 0016 |
| [0018](0018-cooperative-yield-before-preemption.md) | 协作式让出先于抢占：调度即运行循环，不做 C 栈切换 | Accepted (M11 B1) |
| [0019](0019-two-layer-state-division.md) | 两层状态划分：汇编每异常存 GPR 帧，C 每切换存 EL1/vGIC/vtimer | Accepted (M11 B2) |
| [0020](0020-eager-fp-simd-save.md) | FP/SIMD 急切保存先于惰性陷阱 | Accepted (M11 C) |
| [0021](0021-time-slice-preemption-in-the-run-loop.md) | 时间片抢占：tick 在 run loop 消费，不在中断上下文切换 | Accepted (M11 D) |
| [0022](0022-hypercall-abi-vendor-range-table-dispatch.md) | Hypercall ABI：SMCCC vendor 号段、表分发、身份只来自 vCPU | Accepted (H1/HV-005) |
| [0023](0023-vm-pause-is-a-scheduling-predicate.md) | VM 暂停是调度判据，不是停 guest（异步生效） | Accepted (HV-004 第一刀);语义由 0028 取代 |
| [0024](0024-device-model-reuse-acrn-contract.md) | DM 复用策略：契约对齐 ACRN，代码后期只 vendor virtio 后端 | Accepted (跨里程碑) |
| [0025](0025-stage2-allocator-and-vcpu-scoped-fault.md) | Stage-2 表由分配器建，fault 只停 vCPU | Partially superseded by 0026；fault 补充见 0027 |
| [0026](0026-initial-stage2-ram-authorization.md) | 初始 Stage-2 RAM 映射不得超出 VM 配置授权 | Accepted (XL-003 HV 侧) |
| [0027](0027-abort-classification-and-startup-permissions.md) | 先分类 abort，再允许 MMIO；以 guest 负向访问验证启动前权限 | Accepted (HV-012) |
| [0028](0028-pause-request-vs-execution-confirmation.md) | 暂停的三种语义：请求、执行确认、资源静止 | Accepted (HV-004 第二刀);oracle 覆盖双核/共享核/timer/双计数，场景 3 功能冒烟 |
| [0029](0029-isv0-mmio-instruction-fetch.md) | ISV=0 MMIO：取指、解码、逐元素本地模拟 | Accepted (HV-023a);修订 0006 的 ISV=0 fail-stop |
| [0030](0030-service-vm-kernel-strategy.md) | Service VM 内核：钉主线 LTS + 树外 HSM，不维护内核分支 | Accepted |
| [0031](0031-repository-license.md) | 仓库许可证：BSD-3-Clause，HSM 内核模块 GPL-2.0-only | Accepted (H-180);了结 0024 的许可前置 |
| [0032](0032-multi-arch-targets-and-selection.md) | 多架构目标：ARM64 主线、AMD 第二、Intel 最后；编译期选择后端 | Accepted (H-206);修订 0015、0016 |
| [0033](0033-generic-virq-core.md) | 通用 virq 核心：通用层管“线”，arch 管“控制器” | Accepted (H-218);取代 0010 |
| [0034](0034-arch-neutral-hypercall-abi.md) | 公共 hypercall ABI 去架构语义 | Accepted (H-207) |
| [0035](0035-abi-v1-freeze.md) | 公共 ABI v1 冻结：版本号与兼容规则 | Accepted (H-158);修订 0022 |
| [0036](0036-service-vm-maps-static-user-vm-ram.md) | Service VM 映射静态 User VM 的 RAM（对端 RAM 窗口） | Accepted (H-246) |
| [0037](0037-vm-lifecycle-state-machine.md) | VM 生命周期状态机：槽位、三个状态与生命周期锁 | Accepted (H-227) |
| [0038](0038-dm-launched-vm-ram-from-service-vm.md) | DM 拉起的 VM：槽位启动方式与 Service VM 提供的 RAM | Accepted (H-239) |
| [0039](0039-dm-builds-arm-guest-device-tree.md) | DM 在运行期为 ARM guest 生成设备树，布局与 hypervisor 配置逐项对照 | Accepted (H-241) |
| [0040](0040-vm-events-to-the-device-model.md) | guest 的关机 / 重启经 HSM 的 eventfd 交给 DM | Accepted (H-131) |
| [0041](0041-generic-hv-timer-deadline-queue.md) | 通用 hv_timer：每 pCPU 一条截止时间队列，arch 只给 now / program | Accepted (H-211) |
| [0042](0042-x86-guest-platform-description.md) | x86 guest 的平台描述：精简 ACPI、COM1 DSDT、0xCF9 复位，镜像由 loader 暂存 | Accepted (H-258) |
| [0043](0043-arch-iommu-dma-isolation.md) | 直通设备的 DMA 隔离：通用层管“设备归谁”，arch 管 IOMMU 表 | Accepted (H-222) |
| [0044](0044-msi-passthrough.md) | 直通设备的 MSI / MSI-X：hypervisor 模拟 vMSI，每个向量一个重映射槽，按 guest 的消息注入 | Accepted |
| [0046](0046-guest-test-layout.md) | 按用途划分 Guest 运行代码与测试代码 | Accepted |
| [0047](0047-dm-virtio-source-layout.md) | 已适配的 ACRN Virtio 源码直接归入 Device Model | Accepted；修订 0024、0031 的存放位置 |
