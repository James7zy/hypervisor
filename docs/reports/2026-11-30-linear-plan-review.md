# Hyper（P-H-3）研发计划架构与工程审查 — 2026-11-30

## Context

用户要求以 ACRN 为蓝本、面向 ARM64 的 Type-1 Hypervisor，对 Linear 项目 [Hyper](https://linear.app/jamestam/project/hyper-4cbc13150332) 的 8 个里程碑、86 张票做一次**只读**的架构与工程审查，并给出可直接录入 Linear 的修改建议。**本次不修改 Linear。**

依据（全部为实读）：
- 项目描述；文档《Hyper 开发任务地图（按 ACRN HLD 对照）》；已归档的《Hyper 路线图与读法》。
- 56 张票的正文与关系，以及 H1 那 8 张票的全部评论。
- 仓库 HEAD `761f31a`（= `dev`）的代码、ADR-0001…0030、Makefile 与 tests/，以及 2026-11-09 的整体审查报告。

标记约定：
- **[确认]**：在代码或 Linear 数据里直接看到。
- **[风险]**：推断出来、尚未出事的问题。
- **[待验证]**：硬件或规范层面的假设，需要查手册或上板确认。

本次没有运行 `make test`、`make host-test` 或 `make test-linux`。

**Linear 同步**：未同步（用户要求本次只读）。本报告未提交。

---

## 0. 一页结论

1. **ARM64 替换映射总体正确。** VMX→EL2、EPT→Stage-2、APIC→GICv3、VT-d→SMMUv3、PCI virtio→virtio-mmio、ACPI→FDT 都选对了，ADR 纪律和 arch 边界检查也是同类研究项目里少见的好。问题不在方向，在**执行层**。
2. **声明的顺序和实际顺序相反。**
   - 声明顺序是 H1→H2→S1→D1，H1 时间盒到 2026-12-13（还剩 13 天）。
   - 实际上 H1 的 8 张票全部 Todo：11-29 在 7 分钟内批量从 In Progress 退回，没有任何评论说明原因 [确认]。
   - 与此同时，H2 已做完 10/11，S1 已做完 3/9。
   - 后果：S1 已经建在没收口的 H1 上。例如 HSM-004 动态 Stage-2 已 Done，而它依赖的 HV-011 页分配器还是 Todo，只有 64 页的表池，ENOMEM 不回滚，VMID 和页表也不能释放复用 [确认]。
3. **有 4 个已确认的隔离缺陷，Linear 里没有任何一张票覆盖：**
   - (a) `HC_VM_MEM_REGION` 只翻译第一页的 GPA，随后按 `len` 映射连续 PA。`hypercall.c:236`、`stage2.c:216` [确认]。
   - (b) 0–1 GiB 设备区以恒等映射给了**每个** VM（除 GIC 和 UART 窗口外），包括 virtio-mmio 和 PCIe 窗口。`stage2_build.c:78-95` [确认]。
   - (c) `CNTHCTL_EL2=0x3` 把 EL1 物理 timer 直通给 guest，但 CNTP_* 不随 vCPU 保存 [确认]；共享 pCPU 的两个 VM 会互相踩 [风险]。
   - (d) Lower-EL SError 走 `panic_vector`，一个 guest 就能停掉整颗 pCPU 以及上面的其它 vCPU。`vectors.S` [确认]。
4. **vGIC 的 LR 用法会卡住 D1 和直通。** 4 个 LR 按固定角色划分：LR0 给 vtimer，LR1 是唯一的 SPI 槽，LR2/3 给 SGI；SPI 等待集深度只有 2，注入目标固定是 vCPU0 [确认]。等 virtio、直通出现多个 SPI 和多个 vCPU 目标，这会成为正确性和性能瓶颈 [风险]。KVM 和 Xen 都用的是“按优先级动态分配 LR + underflow 维护中断”的通用分配器。ADR-0010 仍标 Accepted，但已经和代码不符。
5. **Service VM 侧没有 upcall 中断。** HSM 用 kthread 加 `msleep` 轮询 io_req [确认]。ACRN 的做法是向 Service VM 注入一个 upcall 向量。D1 的 virtio 时延要靠这一项，Linear 里没有票。
6. **票面质量是最大的工程短板。**
   - 86 张票里只有 H-180 写了验收标准。验收范围靠评论里每个切片的 spec 临时界定。
   - 依赖关系大多只写在正文里。仅有的几条 relation 中，有方向反的（H-125 被 H-131 阻塞），也有过时的（Done 的 H-139 被 Todo 的 H-125 阻塞）。
   - 项目描述里“先读”的链接指向一份已归档的文档。

7. **多架构（ARM 主线，另有 AMD SVM 和 RISC-V H 扩展）。** core/arch 边界的基础已经打好。P0–P2 本来就要动的接缝有 6 处，最好现在一起做中性化：hypercall ID 编码、公共 ABI 里的中断号、虚拟中断模型、页分配器、VM 配置 schema、DM 的 virtio 传输层。其它架构的代码一律不提前写。第二架构建议先做 RISC-V。见 §9。

**最小修正路径**：
1. 按 CLAUDE.md 的“到期即止”规则提前收口 H1：已交付的切片关单，余量拆进消费它的阶段。
2. 加一个两周的“隔离修补”小阶段，只修上面 4 个缺陷，加 vGIC LR 的 ADR。
3. D1 先做“DM 服务一个**静态配置**的 VM1”（virtio-console），把动态建 VM 推到下一阶段。这样 D1 不必等 HV-004 和 HV-011 的完整资源回收。

---

## 1. 项目总体评价

| 维度 | 分 | 依据 |
|---|---|---|
| 架构合理性 | 7 | **加分**：ARM 原生替换选对；ADR-0015 arch 边界有脚本强制；单一 CNTHP 编程点；hypercall 调用者身份取自当前 vCPU（ADR-0022）。**扣分**：固定角色的 LR 分配；全局 8 项 MMIO 总线不分 VM；io_req 无 upcall；设备区对所有 VM 恒等映射。 |
| 需求完整性 | 6 | **加分**：HLD 逐章对照很全，“不立票”理由也写清了。**扣分**：上述 4 个隔离缺陷、upcall、LR 分配器、SError/RAS 策略、guest 物理 timer、性能基线、RK3588 非 SMMU 的 IOMMU（Rockchip 自研）都没有票。 |
| 任务拆解质量 | 4 | **扣分**：票是“功能清单条目”，不是交付单元，几乎没有验收标准；多票混装（H-129 特权标记 + 事件通道；H-114 三件不相关的事；H-123 诊断、写保护、补页、脏页）；切片只活在评论里，导致 H1 票“做了又退回”。 |
| 模块边界 | 6 | **加分**：HV / HSM / DM / XL 分层清楚。**扣分**：XL 票互相重叠——XL-001 / XL-003 / DM-004 都管布局；HV-004 / XL-002 / HSM-002 / DM-003 都管生命周期事件；HV-030 / DM-011 / DM-007 都管控制台；HV-028 / XL-006 都管 DMA 隔离。 |
| 依赖关系 | 3 | relation 大多缺失；已有的有错有过时（见 §3）；H-180 自称阻塞整个 D1，却没挂任何 blocks。 |
| 研发顺序 | 5 | **加分**：按依赖波次切 H/S/D 的思路对。**扣分**：实际执行偏离；关键路径写的是“HV-011→…”，HV-011 却没收口。 |
| 可测试性 | 7 | **加分**：18 个 host 测试文件、28 个 QEMU 目标、带 sha256 的双 Linux gate、负例测试。**扣分**：无 CI（ADR-0009）；没有压力、长稳、性能测试；vgic LR、vtimer、vuart 没有 host 测试；票面不引用 gate 目标。 |
| 工程可维护性 | 6 | **加分**：ADR、提交规范、边界脚本齐全。**扣分**：文档漂移——README 仍写“no scheduler”，current-architecture §2/3/4/8 过时，ADR-0010 过时，ADR-0030 没进索引；`hypervisor/dm/` 是 EL2 代码却叫 dm，容易误读。 |
| 技术风险控制 | 5 | **加分**：ADR-0017 及“前置时间盒”规则。**扣分**：已确认的隔离缺陷没有立票；多张“待确认”票没有对照 RK3588 实际硬件就挂着（见 §2）；SMMUv3 被标“待确认”，但 QEMU `virt,iommu=smmuv3` 现在就能测。 |

---

## 2. ACRN 与 ARM64 架构适配矩阵

| 子系统 | ACRN 设计 | ARM64 对应机制 | 复用策略 | Linear 覆盖 | 风险 |
|---|---|---|---|---|---|
| 启动与初始化 | multiboot、VMX on、静态 scenario | head.S 检查 EL2，EL2 Stage-1 恒等映射，静态 board.h（ADR-0008） | 复用“静态 scenario 配置”的思想，代码重写 | HV-001 ✅、XL-007 ⏸ | EL2 映像 RWX（HV-038 ⏸）；不解析 DTB，上 RK3588 必须补 |
| CPU、SMP、PSCI | INIT-SIPI、per-cpu、vLAPIC 启动 AP | TPIDR_EL2 per-cpu；虚拟 PSCI CPU_ON/OFF；物理 PSCI 拉起从核 | 复用 per-cpu 思想；PSCI 重写 | HV-006 ⚪（片 A 已交付） | SYSTEM_RESET 等同关机，VM 不能重启 [确认]；无 MIGRATE |
| VM/vCPU 生命周期 | vm_state 状态机，create/start/pause/reset/destroy hypercall | 同一语义，ARM 无差异 | **可直接复用设计** | HV-004 ⚪、XL-002 ⚪、HSM-002、DM-003 | 没有 VM 级状态机、没有 create/destroy [确认]；四张票职责重叠 |
| 上下文与世界切换 | VMCS 自动保存 + 软件补齐 | 软件保存 18 个 EL1 sysreg、FP（eager）、vtimer、vGIC LR/VMCR | 必须重写 | HV-002 ✅ | CNTP_* 不保存；PMU、ACTLR 等残留（代码注释已承认） |
| EL2 异常与 Trap | VM-exit reason 表分发 | ESR.EC 表分发；fail-stop 已改为按 vCPU 停（park） | 复用“表驱动分发 + fail-stop”思想 | HV-005 ✅、HV-009 ⏸ | SError、AArch32、EL2 sync 都会 panic 整颗 pCPU；没有 RAS 策略 |
| Stage-2 与内存 | EPT + 静态 per-VM 内存 + mmu 页池 | VTTBR/VTCR，4K 粒度，39 位 IPA，VMID | 复用 EPT 操作 API 形态（map/unmap/modify）与“静态分区” | HV-011/012/013、XL-003 全部 ⚪ | 64 页表池；不能拆块；VMID 静态；设备区对所有 VM 恒等映射；MEM_REGION 只翻译首页 |
| GICv3/v4 与虚拟中断 | vLAPIC、vIOAPIC、posted interrupt | ICH_LR 软件注入；HW=1 转发 vtimer；GICv4 直接注入 | **必须按 ARM 重新设计**；参考 KVM `vgic_flush_lr_state` 与 Xen `gic_restore_pending_irqs` | HV-015~018 ✅、HV-019 🔵、HV-020/021 ⏸ | LR 固定角色 + 单 SPI 槽 + 注入固定给 vCPU0；IROUTER 没实现；ADR-0010 过时 |
| Generic Timer | vLAPIC timer、TSC deadline | CNTV 直通 + HW 转发 PPI27；CNTHP 多路复用；CNTVOFF | 必须重写 | HV-007 ✅、HV-008 ⏸ | CNTP 直通但不切换；HV-008 描述把物理与虚拟 timer 混为一谈 |
| vCPU 调度 | noop（分区）/ BVT / IORR，sched_object | 每 pCPU 一个 RR 队列 + 10 ms 时间片，可用 WFI 让出 | 复用 ACRN“调度器可插拔 + 分区一等”的思想（GoF Strategy） | HV-003 ✅、HSM-003 ⏸ | 无优先级、无迁移；共享 pCPU 时 RT 时延没有上界 |
| MMIO 与设备模拟 | io_req 共享页 + upcall 向量 + DM | ESR ISV=1 解码 / ISV=0 取指解码；io_req 页；**缺 upcall** | io_req 页布局直接复用 ACRN（已用 `_Static_assert` 固定） | HV-023/024/025 ✅、HSM-007、XL-005 | 全局 MMIO 总线不分 VM；轮询 + msleep 带来毫秒级时延 |
| PCIe 与设备直通 | vPCI、PCI 直通、MSI 重映射 | ECAM 模拟、BAR 进 Stage-2、MSI 走 ITS | 复用 vPCI 配置空间模拟的思想；MSI 部分必须重写 | HV-027、HV-037、DM-012、HSM-009 ⏸ | 零实现；MSI-X 依赖 ITS（HV-021 待确认），这层依赖没写出来 |
| SMMUv3 / IOMMU | VT-d 页表、中断重映射 | SMMUv3 STE→S2；RK3588 大量 Rockchip 自研 IOMMU [待验证] | 复用“每 VM 一个 DMA 域”的思想；驱动重写 | HV-028 ⏸（待确认）、XL-006 | QEMU 现在就能测，却挂“待确认”；RK3588 的非 SMMU IOMMU 没有票 |
| 资源隔离与安全 | 静态分区、FFI、MBA/CAT | Stage-2、VMID、MPAM（v8.4+） | 复用 FFI 原则 | XL-003、HV-014/035/036/038 | 上面 4 个隔离缺陷；MPAM 在 RK3588（A76/A55，v8.2）上不存在 [待验证] |
| Hypercall 与管理接口 | VMCALL、hcall 表、只允许 Service VM | HVC + SMCCC vendor 范围，表驱动，ANY/SERVICE 两类角色 | 复用 ACRN 的 hcall ID 与语义 | HV-005 ✅ | MEM_REGION 校验缺陷；角色只有两类 |
| Service VM、DM、HSM | ACRN kernel + HSM + acrn-dm | 主线 LTS + out-of-tree HSM（ADR-0030）；DM 计划 vendor ACRN DM（ADR-0024） | DM 尽量复用 ACRN 用户态代码（BSD-3） | HSM-001/004/005 ✅，其余 ⏸；DM 0/14 | `devicemodel/` 为空；LICENSE 文件内容是 `TBD`（H-180） |
| 调试、日志、可观测性 | console/shell/vUART，sbuf + acrntrace/acrnlog | PL011 归 EL2 + shell；per-vCPU 退出计数 | 复用 sbuf 设计 | HV-022/022a ✅、HV-030/032、HSM-011 ⏸ | 无 trace 缓冲；printk 与 guest TX 共用一把锁 |
| 测试与 CI | 外部 CI、单元测试、Phoronix 等 | host-test + QEMU gate + Linux gate | 自建 | 没有对应票 | 无 CI；无压力、性能测试 |

**不适合 ARM64、需要改写的 x86 假设**

| 票 | x86 假设 | ARM64 实际情况 |
|---|---|---|
| HV-012 | 正文说“ARM64 无硬件 dirty bit” | 错误。FEAT_HAFDBS（v8.1）可通过 VTCR_EL2.HD 做 Stage-2 硬件脏位；而且本项目根本没有迁移需求，脏页追踪应直接删掉 |
| HV-029 | 把 WBINVD 搬成“DC/IC by IPA→PA 翻译” | ARM 的 DC/IC by VA 不需要 trap。真正要处理的是 set/way 指令（HCR_EL2.TSW/TVM，KVM 做法）以及 Stage-2 cacheability/FWB。当前 HCR 没有置 TSW [确认] |
| HV-033 / HV-034 | ACPI S3/S5、C/P-state | ARM 上是 PSCI SYSTEM_SUSPEND（QEMU 不支持）、cpuidle PSCI 和 SCMI；对分区 hypervisor 价值低 |
| HV-020 | GICv4 | RK3588 是 GIC-600（GICv3 + ITS），没有 v4 [待验证] → 建议删除 |
| HV-031 | MPAM（≈ RDT） | 需要 v8.4+，A76/A55 没有 [待验证] → 建议删除或无限期 DEFER |
| HV-013 | 标题写“MAIR” | Stage-2 属性写在描述符的 MemAttr 字段（加上 FWB），不读 MAIR_EL2，标题有误导 |

---

## 3. 现有 Issue 审查

| Issue | 当前需求 | 问题 | 修改建议 | 优先级 | 前置 |
|---|---|---|---|---|---|
| [H-125](https://linear.app/jamestam/issue/H-125) HV-011 | Stage-2 页表、页分配器、VMID/TLB | 主体已交付（5525148）却是 Todo；被 H-131（DM-003）阻塞是**方向反的**；还阻塞已 Done 的 H-139（过时）；一张票装了“分配器”和“VMID/TLB”两件事 | **SPLIT**：本票按已交付范围关单；余量拆成“页池扩容 + ENOMEM 回滚 + 块拆分”（P2）和“VMID 与页表回收复用”（P2，随 VM 销毁）；删除这两条错误的 relation | High | — |
| [H-123](https://linear.app/jamestam/issue/H-123) HV-012 | fault 分类、权限、写保护 | 分类与 RO/XN 已交付；“无硬件 dirty bit”说法错误；混装 | **UPDATE + 关单**：余量“运行期 protect + TLBI 协议”并入新票 NEW-A3；删掉脏页追踪 | High | — |
| [H-127](https://linear.app/jamestam/issue/H-127) HV-013 | Stage-2 属性与 MAIR | 标题误导；剩余部分只能在真机验证 | **UPDATE**：改名“Stage-2 内存属性（MemAttr/FWB）”；**REORDER** 到 P4（真机），作为 XL-007 的子票 | Medium | XL-007 |
| [H-124](https://linear.app/jamestam/issue/H-124) XL-003 | IPA/PA 布局与隔离契约 | HV 侧 RAM 边界已交付；和 XL-001、DM-004 重叠；“设备白名单”没做，正好对应缺陷 (b) | **MERGE**：XL-001 并入本票；**UPDATE**：设备区按 VM 配置映射作为 P0 验收项 | **Urgent** | — |
| [H-128](https://linear.app/jamestam/issue/H-128) XL-001 | VM 配置与资源描述 | 没有任何交付；11-06 改成 In Progress 却没做事 | **MERGE** → H-124 | — | — |
| [H-107](https://linear.app/jamestam/issue/H-107) HV-004 | 生命周期状态机 | pause/确认已交付（ADR-0028）；create/destroy/reset 没做；和 XL-002、HSM-002、DM-003 重叠 | **SPLIT**：本票按“pause 语义”关单；新开 NEW-B1“VM create/destroy/reset 与资源回收”放 P2 | High | — |
| [H-109](https://linear.app/jamestam/issue/H-109) HV-006 | PSCI/SMCCC 代理 | 片 A 已交付；卡在执行通道（独立核验被拒）；SYSTEM_RESET 不是真重启 | **UPDATE + 关单**；SYSTEM_RESET 真重启并入 NEW-B1 | Medium | — |
| [H-129](https://linear.app/jamestam/issue/H-129) XL-002 | Service VM 特权标记 + lifeline | 从未开工；hypercall 角色已经实现了“特权标记”的一部分 | **SPLIT**：特权标记部分按“已由 HV-005 角色表覆盖”关掉；lifeline 事件通道并入 NEW-B1 / DM-003 | Low | NEW-A2 |
| [H-142](https://linear.app/jamestam/issue/H-142) HV-019 | PTDEV | 前置阶段（单 LR SPI 多路复用）已合入；阶段二还要做物理 GICD、ASSIGN、IROUTER；固定角色 LR 是短期方案 | **UPDATE**：阶段二开工前先做 NEW-A5（LR 分配 ADR）；IROUTER 和多 vCPU 目标纳入本票验收 | High | NEW-A5 |
| [H-148](https://linear.app/jamestam/issue/H-148) HSM-007 | io_req 轮询与分发 | 只有内核态 kthread 轮询；没有 upcall；当前分支 `feature/hsm007-io-req` 和 Backlog 状态不符 | **UPDATE**：验收改为“通过 ioctl 交给用户态 + upcall 唤醒”；依赖 NEW-A4 | High | H-147、NEW-A4 |
| [H-158](https://linear.app/jamestam/issue/H-158) XL-005 | 端到端 I/O 协议与 ABI 版本化 | 设计、实现、测试混在一起；和 HSM-007、DM-010 重叠 | **UPDATE**：只保留“写 ABI v1 冻结的 ADR + 一个端到端 gate 用例” | High | H-148 |
| [H-110](https://linear.app/jamestam/issue/H-110) HSM-002 | VM 生命周期 ioctl | 依赖 HV-004 的 create/destroy，没挂 relation | **REORDER** 到 P2，blockedBy NEW-B1 | Medium | NEW-B1 |
| [H-118](https://linear.app/jamestam/issue/H-118) HSM-003 | vCPU 亲和与 RT 绑核 | 亲和是静态的；HV 侧没有对应能力 | **DEFER** 到 P5 | Low | NEW-B1 |
| [H-140](https://linear.app/jamestam/issue/H-140) HSM-006 | 直通中断下发 | 缺 blockedBy H-142 | relation 补齐；放 P3 | Medium | H-142 |
| [H-145](https://linear.app/jamestam/issue/H-145) HSM-008 | 内核态快路径（待确认） | 正文自己说“首版可恒不启用” | **DEFER**（D2 / S2） | Low | — |
| [H-180](https://linear.app/jamestam/issue/H-180) LICENSE | 定许可证 | 只有用户能定；没挂 blocks；打的是 Feature 标签；LICENSE 文件内容是 `TBD` [确认] | **KEEP**；改成决策类标签；blocks H-112 | **Urgent（用户决策）** | — |
| [H-112](https://linear.app/jamestam/issue/H-112) DM-001 | DM 进程骨架与 vmmapi | 被 H-110（P2）阻塞，P1 就开不了工 | **UPDATE**：P1 版本只附着静态 VM，不调用 create；blockedBy H-180、H-148 | High | H-180、H-148 |
| [H-121](https://linear.app/jamestam/issue/H-121) / [H-131](https://linear.app/jamestam/issue/H-131) / [H-126](https://linear.app/jamestam/issue/H-126) DM-002/003/004 | 镜像加载、生命周期、RAM 布局 | 都需要动态 VM | **REORDER** 到 P2；删除 H-131→H-125 这条反向依赖 | Medium | NEW-B1 |
| [H-134](https://linear.app/jamestam/issue/H-134) DM-005 | 虚拟中断线路模型 | 和 XL-004 重叠；正文里有 PCI INTx（x86 残留） | **UPDATE**：消费 XL-004 的 INTID 表；删掉 INTx | Medium | H-137 |
| [H-162](https://linear.app/jamestam/issue/H-162) / [H-153](https://linear.app/jamestam/issue/H-153) DM-010/006 | MMIO 注册表、virtio-mmio | 合理 | **KEEP**；放 P1 | High | H-112 |
| [H-155](https://linear.app/jamestam/issue/H-155) DM-007 | virtio-console | 和 DM-011 重叠；缺 blockedBy H-153 | **KEEP**，作为 P1 出口设备；去掉“多路复用” | High | H-153 |
| [H-160](https://linear.app/jamestam/issue/H-160) / [H-159](https://linear.app/jamestam/issue/H-159) DM-008/009 | blk、net | 缺 blockedBy H-153 | relation 补齐；放 P2 | Medium | H-153 |
| [H-157](https://linear.app/jamestam/issue/H-157) DM-011 / [H-181](https://linear.app/jamestam/issue/H-181) HV-030 | vUART、console | 互相重叠；HV-030 自己前后矛盾 | **MERGE**：HV-030 只保留“release 构建关 shell”；vUART 归 DM-011；放 P5 | Low | — |
| [H-156](https://linear.app/jamestam/issue/H-156) DM-013 / [H-188](https://linear.app/jamestam/issue/H-188) HV-037 | RT 的 DM 旁路、Split DM | 范围模糊，没有可测标准 | **DEFER**；两张合并成一张 | Low | P3 |
| [H-161](https://linear.app/jamestam/issue/H-161) DM-012 | PCIe 呈现 | MSI-X 依赖 ITS，没写出来 | **DEFER** 到 P3 之后；blockedBy H-138 | Low | H-138 |
| [H-146](https://linear.app/jamestam/issue/H-146) HV-027 | MMIO 直通 | 缺 relation；有 DMA 的设备在没有 SMMU 时不能直通 | **UPDATE**：首版只做无 DMA 设备（如 PL061、第二个 PL011）；放 P3 | Medium | NEW-A1、H-124 |
| [H-144](https://linear.app/jamestam/issue/H-144) HV-028 / [H-154](https://linear.app/jamestam/issue/H-154) XL-006 | SMMUv3、DMA 隔离协议 | 同一能力拆成两半；“待确认”理由不成立（QEMU 支持 smmuv3）；bounce buffer 降级是过度设计 | **MERGE** → HV-028；规则定为“没有 SMMU 就不直通 DMA 设备”；去掉“待确认”；放 P3 | Medium | H-146 |
| [H-114](https://linear.app/jamestam/issue/H-114) HV-009 | 陷入减法 | 三件不相关的事 | **SPLIT** 或 DEFER；ID 过滤表这部分有价值 | Low | — |
| [H-116](https://linear.app/jamestam/issue/H-116) HV-008 | vtimer offload | 描述把 CNTP 和 CNTV 混为一谈；当前已经是 HW=1 转发 | **UPDATE**：先核实还剩什么（可能已基本完成）；物理 timer 部分并入 NEW-A2 | Low | — |
| [H-170](https://linear.app/jamestam/issue/H-170) HV-029 | cache 维护仿真 | x86 思路（见 §2） | **UPDATE**：改为 set/way trap（TSW）+ FWB；作为 XL-007 子票 | Low | XL-007 |
| [H-143](https://linear.app/jamestam/issue/H-143) HV-020 / [H-182](https://linear.app/jamestam/issue/H-182) HV-031 | GICv4、MPAM | 目标硬件不支持 [待验证] | **REMOVE**（核实后）或无限期 DEFER | — | — |
| [H-184](https://linear.app/jamestam/issue/H-184) / [H-185](https://linear.app/jamestam/issue/H-185) HV-033/034 | 电源管理 | ACPI 思路 | **DEFER**；HV-033 只保留“所有 VM 关机后再关机” | Low | — |
| [H-189](https://linear.app/jamestam/issue/H-189) HV-038 | EL2 W^X、不映射 guest 内存 | ISV=0 取指依赖 EL2 能读 guest RAM [确认] | **KEEP**，放 P5；验收要包含“ISV=0 改用临时映射” | Medium | — |
| [H-175](https://linear.app/jamestam/issue/H-175) XL-007 | RK3588 bring-up | 太大；多张票把真机验证推到这里，却没有检查清单 | **SPLIT**：DTB/board → UART/GIC/timer → 单 VM → 双 VM；收纳 HV-013、HV-029 | Medium | P2 |
| Done 票（H-120/119/115/113/139/135/132/136/137/150/149/147/111/130/141） | — | H-139 带一条过时的 blockedBy；H-137（XL-004）的所有权表只能查询，注入路径不检查它 [确认] | 删除过时 relation；“注入前检查所有权”并入 NEW-A5 | — | — |

---

## 4. 缺失需求清单

| 建议新增任务 | 模块 | 新增原因 | 优先级 | 验收标准 |
|---|---|---|---|---|
| **NEW-A1** MEM_REGION 逐页翻译与归属校验 | HV / Hypercall | 缺陷 (a)：`len>4K` 时可映射调用者不拥有的 PA | Urgent | host-test：跨越调用者 RAM 末尾的 MAP 返回 EINVAL；逐页 gpa2hpa；不连续的 PA 能正确映射；`make test` 全绿 |
| **NEW-A2** guest 物理 timer：trap 或随 vCPU 保存 | HV / Timer | 缺陷 (c) | Urgent | 二选一：CNTHCTL 清掉 EL1PCEN 后 trap 并模拟，或把 CNTP_CTL/CVAL 加进 vCPU 上下文；QEMU 场景：VM0 写 CNTP 不影响同 pCPU 上的 VM1 |
| **NEW-A3** 设备区按 VM 配置授权（并入 XL-003） | HV / Stage-2 | 缺陷 (b) | Urgent | 配置表逐 VM 列出设备窗口；VM1 访问未授权设备走 fault（park 或注入 abort）；新增 QEMU 负例场景 |
| **NEW-A4** io_req upcall 通知 | HV + HSM | 当前轮询 + msleep；ACRN 的做法是 upcall 向量 | High | HV 在发布 io_req 时向 Service VM 注入一个保留 PPI/SPI；HSM 改为中断驱动；`make test-linux` 里 io_req 往返时延 < 100 µs（QEMU TCG 参考值，写进报告） |
| **NEW-A5** ADR：虚拟中断通用核心 + arch 注入后端（ARM 后端 = LR 通用分配） | HV / vIRQ | 固定角色 LR 不能扩展；ADR-0010 过时；注入不查所有权；中断模型是三架构共有的接缝（§9） | High | ADR 写出：common 层负责 per-vCPU pending 集、优先级、目标 vCPU、所有权检查；arch 后端负责投递（GIC 按优先级挑 LR + 溢出 + underflow 维护中断）；替代 ADR-0010；host-test 覆盖 common 层的选择逻辑 |
| **NEW-A6** Guest SError / AArch32 / 未知异常的隔离 | HV / Trap | 缺陷 (d) | High | lower-EL SError 只 park 当前 vCPU（或注入 vSError），不 panic pCPU；QEMU 负例：VM1 触发 SError 后，VM0 仍然可用 |
| **NEW-A7** 文档漂移清理 | Docs | README、current-architecture、ADR-0010/0030 索引、`vgic.h:66`、Makefile 注释 | Medium | 每一处都有对应修改；一个 doc 提交 |
| **NEW-B1** VM create/destroy/reset 与资源回收 | HV / VM 管理 | 从 HV-004 / HV-011 / HV-006 拆出来的余量 | High（P2） | create→run→destroy 循环 100 次：页池、VMID 无泄漏；PSCI SYSTEM_RESET 能真正重启；配合 HV-035 清零 |
| **NEW-C1** 长稳与并发压力 gate | Test | 没有压力测试 | Medium | `make test-soak`：双 VM 运行 stress-ng 加 io_req 往返 30 分钟，无 panic、无 RCU stall |
| **NEW-C2** 性能基线 | Test | 没有基线，回归无法发现 | Low | 测 hypercall 往返、MMIO trap 往返、vIRQ 注入时延、上下文切换的 CNTVCT 计数；数值写进报告，后续每个阶段对比 |
| **NEW-C3** 本机定时回归 | CI | ADR-0009 不设 CI | Low | 本机 cron 每晚在 `dev` 上跑 `make host-test test`，失败写进日志（不违背 ADR-0009，只是自动化） |
| **NEW-D1** RK3588 IOMMU 盘点（SMMU-600 与 Rockchip IOMMU） | 平台 | 真机 DMA 隔离的前提 [待验证] | Low | 一份清单：哪些主设备经过 SMMUv3，哪些经过 rk-iommu，哪些没有 IOMMU；据此决定直通白名单 |

---

## 5. 优化后的项目结构

**改法**：把“里程碑 = HLD 章节、标签 = 顺序”换成“**里程碑 = 可运行阶段**（带日期，Linear 的进度条才有意义）、**标签 = HLD 章节**（`hld:memory` 等）”。层级不增加：Project → Milestone → Issue，必要时再加一层 Sub-issue。

```
Hyper
├─ P0 收口与隔离修补（至 2026-12-13，时间盒 2 周）
│   ├─ H-124 XL-003 隔离契约（并入 XL-001、NEW-A3）
│   ├─ NEW-A1 MEM_REGION 逐页校验
│   ├─ NEW-A2 guest 物理 timer
│   ├─ NEW-A6 SError 隔离
│   ├─ NEW-A5 ADR：LR 分配
│   ├─ NEW-A7 文档漂移
│   └─ H1 关单：H-125/123/107/109/129 按已交付范围关单，余量转去 NEW-B1 等
├─ P1 Service VM 服务第一个 virtio 设备（至 2027-01-20）
│   ├─ H-180 LICENSE（用户决策）
│   ├─ NEW-A4 upcall → H-148 HSM-007 → H-158 XL-005（ABI v1）
│   ├─ H-112 DM-001（附着静态 VM1）→ H-162 DM-010 → H-153 DM-006 → H-155 DM-007
│   └─ H-142 HV-019 阶段二（依赖 NEW-A5，可与 DM 并行）
├─ P2 动态 VM 与存储网络（至 2027-03）
│   ├─ NEW-B1 create/destroy/reset（含 H-125 余量、H-186 HV-035 清零）
│   ├─ H-110 HSM-002 → H-121/131/126 DM-002/003/004
│   ├─ H-160 virtio-blk、H-159 virtio-net
│   └─ NEW-C1 长稳 gate、NEW-C2 性能基线
├─ P3 直通与 DMA 隔离（QEMU smmuv3）
│   ├─ H-146 HV-027（先做无 DMA 设备）→ H-144 HV-028（并入 XL-006）
│   └─ H-140 HSM-006、H-151 HSM-009
├─ P4 RK3588 真机
│   └─ H-175 XL-007（拆子票；收纳 H-127、H-170、NEW-D1）
└─ P5 尾部（无期限）：RT（HV-008/009/010、HSM-003、DM-013+HV-037）、trace（HV-032、HSM-011）、
    加固（HV-038、HV-014）、电源、D2 设备、ITS/PCIe（HV-021、DM-012）；REMOVE 候选：HV-020、HV-031
```

---

## 6. 研发路线图

### 模块依赖图

```mermaid
flowchart LR
  subgraph Done["已完成基座"]
    BOOT[HV-001 EL2 基座] --> CTX[HV-002 上下文]
    CTX --> SCHED[HV-003 调度]
    SCHED --> HC[HV-005 Hypercall]
    GIC[HV-015~018 vGIC] --> MMIO[HV-023/024 MMIO trap]
    MMIO --> IOREQ[HV-025 io_req 页]
    HC --> HSM1[HSM-001/004/005]
  end
  subgraph P0["P0 隔离修补"]
    A1[NEW-A1 MEM_REGION]
    A2[NEW-A2 物理 timer]
    A3[XL-003 + 设备授权]
    A6[NEW-A6 SError]
    A5[NEW-A5 LR 分配 ADR]
  end
  subgraph P1["P1 第一个 virtio"]
    LIC[H-180 LICENSE]
    UP[NEW-A4 upcall]
    HSM7[HSM-007 分发]
    DM1[DM-001 静态附着]
    DM10[DM-010] --> DM6[DM-006 virtio-mmio] --> DM7[DM-007 console]
    PT[HV-019 阶段二]
  end
  subgraph P2["P2 动态 VM"]
    B1[NEW-B1 create/destroy] --> HSM2[HSM-002] --> DM234[DM-002/003/004]
    BLK[DM-008/009 blk/net]
  end
  subgraph P3["P3 直通"]
    MP[HV-027] --> SMMU[HV-028 SMMUv3]
    HSM6[HSM-006/009]
  end
  IOREQ --> UP --> HSM7 --> DM1
  LIC --> DM1 --> DM10
  HSM1 --> A1
  GIC --> A5 --> PT --> HSM6
  A3 --> MP
  DM6 --> BLK
  DM7 --> B1
  A3 --> B1
  PT --> MP
  P2 --> XL7[P4 XL-007 RK3588]
```

### 关键路径

```mermaid
flowchart LR
  L[H-180 LICENSE<br/>用户决策] --> D1[DM-001]
  U[NEW-A4 upcall] --> H7[HSM-007] --> D1 --> D10[DM-010] --> D6[DM-006] --> D7[DM-007 virtio-console<br/>= P1 出口]
  D7 --> B1[NEW-B1 动态 VM] --> H2[HSM-002] --> D234[DM-002/003/004] --> BLK[virtio-blk 启动 rootfs<br/>= P2 出口]
```

**可以并行的工作**：
- P0 的隔离修补，与 H-180 决策、NEW-A4 并行。
- HV-019 阶段二（依赖 A5），与 DM 线并行。
- NEW-C1、NEW-C2，与 P2 并行。
- P5 的 RT 项随时可以插空。

### 各阶段说明

| 阶段 | 目标 | 前置 | 必须完成 | 可运行形态 | 验收 | 暂不实现 |
|---|---|---|---|---|---|---|
| P0 | 地基不漏 | — | NEW-A1/A2/A3/A6、A5 ADR、H1 关单 | 现有双 Linux，隔离负例全部通过 | `make test` 加 3 个新负例；`make test-linux` 10/10；host-test 覆盖 A1 | 动态 VM、LR 分配器的实现（只写 ADR） |
| P1 | Service VM 里的 DM 服务一个 User VM 设备 | P0、H-180 | upcall、HSM-007 用户态分发、XL-005 ABI v1、DM-001/010/006/007 | VM1 的 `/dev/hvc0` 由 VM0 用户态 DM 提供 | `make test-linux` 新增 virtio-console 回显；记录 io_req 往返时延 | VM 动态创建、blk/net、PCIe |
| P2 | DM 拉起 VM | P1 | NEW-B1、HSM-002、DM-002/003/004/008/009、HV-035 | DM 从 Image + virtio-blk rootfs 启动 VM1，能关机、重启 | 100 次 create/destroy 无泄漏；soak 30 分钟；性能基线入报告 | 直通、RT |
| P3 | 直通与 DMA 隔离 | P2、A5 | HV-019 完整、HV-027、HV-028、HSM-006/009 | QEMU smmuv3 下，一个带 DMA 的 PCIe/平台设备直通给 VM1 | 越界 DMA 被 SMMU 拦截（负例）；中断直通时延 | ITS/MSI-X、GICv4 |
| P4 | RK3588 | P2 | XL-007 子票、HV-013、HV-029、NEW-D1 | 真机双 VM | 真机检查清单 | GPU/VPU 直通 |
| P5 | 尾部 | 按需 | — | — | 每张票自带验收 | — |

---

## 7. 测试与工程质量审查（要点）

**已有**：
- host-test：18 个文件。
- `make test`：4 项静态检查 + 28 个 QEMU 目标，含 pause、s2perm、s2bounds 等负例。
- `make test-linux`：带 sha256 校验，双 VM 到 shell，并测 HSM ioctl。
- 测试在研发过程中持续加入，没有堆到最后 ✔。

**缺口**：

| 测试类别 | 现状 |
|---|---|
| 多核并发 | 只有 `vcpu_state_race` 与 pause-smp；没有长稳测试 → NEW-C1 |
| 内存隔离 | 只覆盖 RAM 边界；设备区与 MEM_REGION 没有负例 → NEW-A1/A3 |
| 异常 | 没有 SError、AArch32 负例 → NEW-A6 |
| 直通与 DMA | 零 |
| 性能 | 零 → NEW-C2 |
| CI | 无（ADR-0009）→ NEW-C3 用本机 cron 补自动化 |
| vgic LR、vtimer | 没有 host-test → 随 A5 补 |

**追踪关系**：需求（Linear 票）→ 设计（spec/ADR）→ 实现（commit）→ 测试（gate 目标）→ 验收（报告）。这条链目前只在评论里靠人维护。

建议票面固定加一节“验收”，写明 gate 目标名，例如“`make test-qemu-s2bounds` 新增负例 X”。Done 评论按这一节逐项打勾。

**统一票面模板**（所有 UPDATE / ADD 都用这个）：

```
所属层 / ACRN HLD / ARM64 对应物（保留现有三行）
## 目标（一句话，交付什么能力）
## 范围（做）/ 不做
## 验收（可执行：gate 目标 + 负例 + 报告路径）
## 依赖（同步挂 Linear relation，不只写在正文）
```

---

## 8. Linear 修改建议（待用户确认后执行；本次不执行）

### 卫生类（UPDATE，零风险）
1. 项目描述：
   - “先读”链接指向的《Hyper 路线图与读法》已于 11-30 02:02 归档，应改指任务地图，或者取消归档。
   - 描述里“无进行中的切片”和“当前唯一进行中：HV-019”自相矛盾。
2. relation 修正：
   - 删除：H-125 blockedBy H-131；H-139 blockedBy H-125。
   - 新增：H-180 blocks H-112；H-140 blockedBy H-142；H-155/H-159/H-160 blockedBy H-153；H-146 blockedBy H-124；H-143 blockedBy H-138；H-161 blockedBy H-138；H-144 related H-154；H-110 blockedBy NEW-B1。
3. 给 H1 那 8 张票补一条评论，说明 11-29 批量退回 Todo 的原因。如果是误操作，就按 §3 的建议关单或拆分。

### KEEP
H-180、H-162、H-153、H-155、H-142（加验收后）、H-189、全部 Done 票（只删除过时 relation）。

### UPDATE
H-123、H-127、H-124、H-109、H-148、H-158、H-112、H-134、H-146、H-116、H-170、H-181。具体改法见 §3 表格。

### SPLIT
H-125、H-107、H-129、H-175、H-114。

### MERGE
- H-128 → H-124
- H-154 → H-144
- H-181 → H-157（vUART 部分）
- H-188 → H-156

### ADD
NEW-A1…A7、NEW-B1、NEW-C1…C3、NEW-D1，以及多架构的 NEW-M0…M3（见 §9.5）。下面是可直接录入的四张优先票，其余按 §4 表格同样套模板：

> **HV-039 MEM_REGION 逐页翻译与归属校验**（标签 H1→P0，High→Urgent）
> 所属层：Hypervisor。ACRN HLD：Hypercall › set_vm_memory_regions（ACRN 对每个 region 校验 HPA 归属）。
> 目标：`HC_VM_MEM_REGION` MAP 对 `len` 覆盖的每一页，单独用调用者的 Stage-2 翻译 GPA→PA，任何一页失败就整体回滚，返回 EINVAL。
> 不做：块粒度映射优化。
> 验收：host-test 新增 3 例（跨越调用者 RAM 末尾、PA 不连续、len=0）；`make test` 与 `make test-linux` 全绿。
> 依赖：无。修改点：`common/hypercall/hypercall.c:236`、`arch/arm64/mmu/stage2.c:194`。

> **HV-040 Guest EL1 物理 timer 隔离**（P0，Urgent）
> 目标：消除共享 pCPU 上 CNTP_* 的跨 VM 残留。优先方案是把 CNTP_CTL/CVAL 纳入 vCPU 上下文（ADR-0020 eager 风格，改动最小）；备选方案是清 CNTHCTL_EL2.EL1PCEN 后 trap 模拟。
> 验收：新增 QEMU 场景，VM0 设置 CNTP 后切到 VM1，VM1 读到自己的值，且不收到 PPI30；`make test-linux` 10/10。
> 依赖：无。

> **HV-041 Guest SError 与未支持异常不再停 pCPU**（P0，High）
> 目标：lower-EL SError、AArch32 入口只 park 当前 vCPU（与 ADR-0007 的 vCPU 级 fail-stop 一致）；EL2 自身的 sync 异常仍然 panic。
> 验收：QEMU 负例，VM1 触发 SError 后 VM0 shell 仍可用；统计里有对应计数。
> 依赖：无。

> **HV-042 ADR：虚拟中断通用核心与 arch 注入后端**（P0 只出 ADR，ARM 实现进 HV-019 阶段二）
> 目标：
> - common 层 `virq`：per-vCPU pending 集（含优先级、电平/边沿、目标 vCPU），注入前检查 XL-004 所有权表。源 ID 用中性的 virq 号，不用 GIC INTID。
> - arch 后端钩子 `vcpu_arch_virq_flush/sync`：
>   - ARM：按优先级选 LR + 溢出 + underflow 维护中断，IROUTER 决定目标。
>   - AMD：vLAPIC IRR/ISR + VMCB EVENTINJ/V_IRQ，后续可上 AVIC。
>   - RISC-V：hvip.VSEIP，或 AIA IMSIC guest interrupt file。
> - 参考 KVM `vgic_flush_lr_state`、Xen `gic_restore_pending_irqs`、ACRN `vlapic.c`。设计模式：Bridge（common 核心 × arch 投递后端，C 函数钩子），用状态表替代固定槽位。
> 验收：ADR 获批并 Supersede ADR-0010；host-test 覆盖 common 层；x86 stub 链接通过；钩子可移植性表补齐 AMD / RISC-V 两列；HV-019 的验收引用本 ADR。

### REMOVE（先核实硬件再删）
H-143 HV-020（GICv4）、H-182 HV-031（MPAM）。

### REORDER
- H-127、H-170 → P4。
- H-110、H-121、H-131、H-126 → P2。
- H-112 提前到 P1（静态附着）。

### DEFER
H-145、H-118、H-156、H-188、H-161、H-184、H-185、H-114、H-152、全部 D2 票。

---

## 9. 多架构视角（2026-11-30 补充）

**前提（用户口径，2026-11-30）**：目标是 ARM64、x86-64（AMD SVM）、RISC-V（H 扩展）三个架构，现阶段以 ARM 为主。

这与 CLAUDE.md 和 ADR-0016 的现有表述不一致。现有表述是“x86 为第二架构，AMD SVM / Intel VT-x 都做”，而且没有提 RISC-V。按 CLAUDE.md 的规则，扩大范围的决定必须写下来才算数，所以建议新增 NEW-M0（见 9.5）。

### 9.1 已有基础 [确认]

仓库为多架构做的准备比一般项目好，下面这些都应该保留：

- ADR-0015 定了 core / arch 边界，`check-arch-boundary.sh` 用脚本强制执行。
- 21 个 `*_arch_*` 钩子。`make test-x86-stub` 在链接阶段检查：新钩子漏了 stub 就会失败。
- ADR-0015 规定“每个新钩子都要回答 x86/RISC-V 能否实现”，并有一张钩子可移植性表。
- ADR-0015 第 2 节规定：ISA 编码（页表描述符、指令解码、syndrome）必须放在 `arch/`。`s2_table` 和 `insn_decode` 已经迁过去了。
- host-test 用 host gcc 编译 common 代码，事实上就是一个“非 ARM 平台”上的验证。
- io_req 页沿用 ACRN 布局：`type` 字段加 64 B 的 union。x86 以后要加的 PIO 和 PCI 配置空间请求类型都可以直接追加，不破坏现有布局。

### 9.2 三架构对照与分层

| 子系统 | ARM64 | x86-64 AMD SVM | RISC-V H 扩展 | 放 common | 放 arch |
|---|---|---|---|---|---|
| 运行特权级与固件 | EL2，TF-A（EL3），PSCI | host 模式 + VMRUN，UEFI/ACPI | HS 模式，OpenSBI（M 模式） | — | 启动入口、固件调用 |
| 退出分发 | ESR_EL2.EC | VMCB EXITCODE | scause + htval/htinst | 表驱动分发的模式；vCPU 级 fail-stop 策略 | 原因解码、各个 handler |
| 二级地址转换 | Stage-2（VTTBR/VMID） | NPT（nCR3/ASID） | G-stage（hgatp/VMID，Sv39x4/Sv48x4） | **页分配器**、guest 内存区登记与所有权、MEM_REGION 逐页校验（NEW-A1） | 描述符格式、TLB 失效（TLBI / INVLPGA / HFENCE.GVMA） |
| MMIO 指令解码 | ISV=1 时看 syndrome；ISV=0 时取指解码 | 没有 syndrome，必须取指解码 x86 指令（**可复用 ACRN `instr_emul.c`**）；有 DecodeAssists 时可直接拿指令字节 | htinst 给出变换后的指令，为 0 时用 HLVX 取指 | `mmio_bus_dispatch`（已经中性） | 解码器 |
| 中断控制器 | GICv3：LR、HW 转发 | LAPIC/IOAPIC：vLAPIC + EVENTINJ / V_IRQ，后续 AVIC | AIA（APLIC + IMSIC guest file）或 PLIC + hvip | **virq 核心**（NEW-A5）、所有权表（XL-004）、PTDEV 绑定 | 投递后端、虚拟控制器 MMIO 或 MSR |
| guest timer | CNTV 直通 + HW 转发 | 模拟 LAPIC timer / TSC deadline | Sstc 的 vstimecmp，或模拟 SBI set_timer | 每 pCPU 唯一的 deadline 编程点（现在的 `el2_timer_rearm` 模式）与 deadline 队列 | 硬件编程、guest timer 寄存器 |
| vCPU 上下电 | vPSCI | INIT/SIPI（vLAPIC） | SBI HSM 扩展 | `vcpu_state`（OFF / ON_PENDING…，已经中性） | 前端协议 |
| guest 固件接口 | PSCI/SMCCC | — | **SBI 全套**：BASE、TIME、IPI、RFENCE（远程 TLB 失效）、HSM、SRST | — | 各自实现（RISC-V 的工作量明显大于 PSCI） |
| Hypercall | HVC + SMCCC vendor 范围 | VMMCALL（rax = ID） | ECALL + SBI vendor 扩展 EID | 按 (module, index) 查表、角色校验 | **ID 编码与调用约定** |
| IOMMU | SMMUv3 | AMD-Vi | RISC-V IOMMU 规范 | 每个 VM 一个 DMA 域的接口 | 驱动 |
| guest 平台描述 | FDT | ACPI（**可复用 ACRN DM 的 `acpi.c`**） | FDT | VM 配置 schema 的中性核心 | 每个架构一节 |
| virtio 传输 | virtio-mmio（ADR-0011） | 实际只能用 virtio-pci | virtio-mmio | **DM 后端与传输层分离** | — |
| per-CPU 寻址 | TPIDR_EL2 | GS base | sscratch / tp | `percpu` 结构（已接受的耦合） | 入口汇编 |

### 9.3 现在就要中性化的接缝（改动小，晚改代价大）

判断标准：只处理“**跨层对外暴露**，或者 **P0–P2 本来就要动**”的接缝。arch 内部的实现一律不提前写。

| # | 接缝 | 现状 | 为什么现在做 | 落在哪张票 |
|---|---|---|---|---|
| 1 | Hypercall ID 编码 | `include/hypercall.h`（common）写死了 `HVC_VENDOR_BASE 0x87000000` 和 SMCCC 语义 [确认] | 这是 HSM/DM 的 ABI，XL-005 冻结 v1 之后再改，三层都要跟着改 | XL-005：common 层只保留 (module, index)，基址和调用约定移到 arch；HSM uapi 不变 |
| 2 | 公共 ABI 里的中断号语义 | `HC_VM_INJECT_IRQ` 写的是“SPI INTID”，`HC_INTID_QUERY` 用 GIC 编号 [确认]；`common/irq/spi_q.c` 是 GIC SPI 的结构 | 同上，属于 ABI 冻结项 | XL-005 + NEW-A5：ABI 改用 virq 号，由 arch 映射到 INTID / 向量 / EIID |
| 3 | 虚拟中断模型 | 固定角色 LR（§0 第 4 条） | 本来就要重做；做成 common 核心 + 后端，成本基本一样 | NEW-A5 / HV-042 |
| 4 | 页分配器与内存区所有权 | 64 页的 Stage-2 表池在 arch，分配器和格式混在一起 | NEW-B1 本来就要重做。RISC-V G-stage 的根表要求 **16 KiB 连续且对齐**（4 页），分配器从一开始就要支持“连续 N 页 + 对齐” | NEW-B1 / H-125 余量 |
| 5 | VM 配置 schema | 静态 `vm_configs.c`，带 ARM 板级常量 | XL-003 本来就要改；ACRN 的 scenario 是 x86 形状（IOAPIC 引脚、CAT 等），不要照搬 | H-124（XL-003）：中性核心（RAM、vCPU、设备窗口、virq）加每个 arch 一节 |
| 6 | DM 的 virtio 后端与传输层 | `devicemodel/` 还是空的；ACRN DM 的 virtio 后端和 PCI 耦合 | DM-006 是从零写的，现在分开几乎不花成本；x86 必须用 virtio-pci | H-153 DM-006 的验收加一条“后端不依赖传输层”；virtio-pci 不在 P1 做 |

**现在不做的事**：
- 不写 x86 或 RISC-V 的 boot、上下文切换、页表格式、退出解码。
- 不加 `arch/riscv` stub。x86 stub 已经在链接层证明钩子齐全，再加一份 stub 只是多一份要同步维护的文件，得不到新信息。RISC-V 的检查放在可移植性表里，用纸面方式回答。

### 9.4 分层示意

```mermaid
flowchart TB
  subgraph COMMON["common（与架构无关）"]
    SCHED[sched / vcpu_state]
    VMM[vm 生命周期 / pause]
    HCT["hypercall 表 (module,index) + 角色"]
    MEM[页分配器 + 内存区所有权]
    VIRQ[virq 核心 + 所有权表]
    MMIO[mmio_bus / io_req]
    TMR[deadline 队列 + 单一编程点]
  end
  subgraph ARM["arch/arm64"]
    A1[ESR 分发 / ISV 解码]
    A2[Stage-2 格式 / TLBI]
    A3[GIC LR 后端]
    A4[vPSCI / SMCCC ID]
  end
  subgraph AMD["arch/x86 (AMD SVM)"]
    X1[EXITCODE / instr_emul]
    X2[NPT / INVLPGA]
    X3[vLAPIC / EVENTINJ]
    X4[INIT-SIPI / VMMCALL]
  end
  subgraph RV["arch/riscv (H 扩展)"]
    R1[scause / htinst]
    R2[G-stage / HFENCE]
    R3[hvip / IMSIC 后端]
    R4[SBI HSM / RFENCE / vendor EID]
  end
  COMMON -->|"*_arch_* 钩子（Bridge）"| ARM
  COMMON --> AMD
  COMMON --> RV
```

### 9.5 路线图影响与新增票

**阶段**：P0–P4 保持 ARM 主线不变，只把 9.3 的 6 个接缝并进已有票的验收标准。P2 之后加一个 **PX 第二架构验证** 阶段，放在 P3/P4 前后都可以。

**PX 先做 RISC-V 还是 AMD**：建议先做 **RISC-V（QEMU virt）**，用它来验证 hypervisor 核心的接缝：
- 它和 ARM 共用 FDT、virtio-mmio、“固件在下一层”的模型，差异几乎全落在 arch 层。能不能干净地跑起来，直接说明 common 层是否真的中性。
- QEMU 的 H 扩展和 AIA 都已经可用，不需要硬件。
- AMD 这条线的特点是复用 ACRN 的部分多（`instr_emul`、vLAPIC、ACPI、virtio-pci），但它验证的主要是 DM 和 x86 生态的可移植性，不是核心接缝。适合放在 RISC-V 之后。
- 如果 x86 产品化的优先级更高，就把顺序反过来。**这需要你来决定**，然后写进 NEW-M0。

**新增票**：

| 新增 | 内容 | 优先级 | 验收 |
|---|---|---|---|
| **NEW-M0** ADR：三架构目标与第二架构顺序 | 修订 ADR-0016 / CLAUDE.md 的 Project 段：ARM 主线；x86 只做 AMD SVM（Intel VT-x 不做或延后）；加入 RISC-V H 扩展；写明 PX 的顺序与触发条件（P2 出口之后） | P0（只是文档） | ADR 合入；CLAUDE.md 一行同步 |
| **NEW-M1** 钩子可移植性表补齐 | 在现有表上增加 AMD SVM 与 RISC-V 两列，覆盖全部 21 个钩子以及 NEW-A5、NEW-B1 新增的钩子；spec 模板加一行“多架构影响” | P0 | 表里每一格都是“可实现 / 需要改签名（写明原因）” |
| **NEW-M2** PX：RISC-V QEMU virt 最小运行 | HS 模式启动；1 个 VM、1 个 vCPU 的 Linux；G-stage；SBI（BASE / TIME / IPI / RFENCE / HSM / SRST）；hvip 注入 | P2 之后 | common 层零修改（或修改都有 ADR 说明）；同一套 host-test 全绿；guest Linux 能进 shell |
| **NEW-M3** PX′：AMD SVM 最小运行 | VMRUN、NPT、复用 ACRN `instr_emul`、vLAPIC | NEW-M2 之后 | 同上 |

---

## 验证（本审查自身）
- 数据来源：Linear 项目、里程碑、2 份文档、56 张票的正文与关系、H1 8 张票的评论；仓库 HEAD `761f31a`。
- 以下代码亲自读过：`hypercall.c:225-243`、`stage2.c:194-225`、`vtimer.c:34`、`stage2_build.c:75-95`、`vectors.S`、`vgic_v3_mmio.c:42-52`。
- 其余代码事实来自只读探查，带文件和行号，可复核。
- 未做：没有运行任何 make 目标；30 张票（主要是 D2 和 Done 票）没读评论；RK3588 的 GIC-600、MPAM、SMMU-600 结论来自记忆，标为 [待验证]，删除 HV-020/031 前必须查 TRM。
