# 当前实现与开发 loop 总体 review

> 本地审查日期：2026-11-09（America/Los_Angeles；UTC 已为 11-10）。
> 源码快照：`3be19d3a7d67471be04e29850b30754823c3b7f4`，分支 `dev`。
> 近期审查区间：`94d6289...3be19d3`，即本地 11-05 前最后一笔提交之后的 86 笔提交。
> 方法：主审查梳理运行链路与重跑门禁；两个独立 reviewer 分别核对 Standards / Spec。
> 本文是实现与证据的时间点快照，不是新路线图，不代替切片独立验收，也不修改实现。


**可直接打开的图：** [系统全景](artifacts/2026-11-09-overall-review/overview.svg) · [运行拓扑](artifacts/2026-11-09-overall-review/topology.svg) · [对象与所有权](artifacts/2026-11-09-overall-review/objects.svg) · [暂停确认时序](artifacts/2026-11-09-overall-review/pause-sequence.svg) · [开发 loop](artifacts/2026-11-09-overall-review/development-loop.svg)。

## 一句话判断

**已经是能运行双 Linux、共享物理 CPU 并抢占调度、具有初步管理接口和启动内存隔离的 ARM64
研究型 Type-1 hypervisor；尚不是完整的 ACRN 式 Service VM + HSM + 用户态 Device Model 系统。**

最近几天的 loop 产生了可执行能力，而非只产出设计文档。当前主要风险是**实现状态、
验收状态与读者入口不同步**；不能用“已有接口”替代“已完成运行期协议”，也不能用
“现有门禁全绿”替代尚未建立的专用验收。

## 1. 系统全景：代码已经在哪里，哪里还没有

图中绿色表示已有实现且本轮现有门禁通过；黄色表示实现存在但专用验收未闭合；灰色虚线
表示尚未建立的端到端能力。绿色不表示生产级安全认证，也不表示支持任意配置。
本图展示模块职责和分层关系，不是逐函数调用顺序；实际 trap 先由 ARM 入口适配到通用策略。

```mermaid
flowchart TB
    G["两个 Linux Guest / SVM 测试 Guest<br/>默认 Linux：每 VM 两个 vCPU"]
    subgraph CORE["EL2 通用层：VM、调度、管理与设备策略"]
        direction LR
        HC["common/hypercall<br/>身份与角色检查<br/>QUERY / PAUSE / RESUME"]
        VM["common/vm<br/>静态 VM 配置<br/>vCPU 状态"]
        S["common/sched<br/>固定 affinity / 每核 RR<br/>10 ms 抢占"]
        MM["common/mmu/s2_table<br/>静态页表池<br/>map / unmap / protect"]
        IO["common/io + dm<br/>MMIO / vuart<br/>console / EL2 shell"]
        P["暂停 epoch + 每 affinity 核 ack<br/>EXEC_QUIESCED：host 已验证<br/>专用硬件观察待完成"]
        HC --> VM
        VM --> S
        HC -. 确认语义 .-> P
    end
    subgraph ARM["arch/arm64：真实运行的架构实现"]
        direction LR
        CTX["boot + guest + vmexit<br/>EL2 启动 / 上下文<br/>PSCI / abort 分类"]
        INTR["irq + vgic + timer<br/>物理 GIC / 虚拟 IRQ<br/>vtimer / CNTHP"]
        S2["mmu<br/>精确启动 RAM 映射<br/>Stage-2 激活"]
    end
    HW["QEMU virt / ARM64<br/>物理 PL011 由 EL2 管理"]
    subgraph LIMITS["尚未形成的端到端能力 / 未验收边界"]
        direction TB
        DM["HSM + io_req + 用户态 DM<br/>动态 VM 创建销毁 / virtio 后端"]
        LIVE["运行期 Stage-2 修改协议<br/>TLBI / 内存回收 / DMA 静止"]
        OTHER["RK3588 / x86 运行<br/>x86 当前仅链接检查 stub"]
    end
    G -->|trap / HVC / MMIO 的架构适配| CORE
    CORE -->|arch hooks 与架构机制| ARM
    ARM --> HW
    CORE -. 不将局部接口等同于完整能力 .-> LIMITS
    classDef done fill:#e8f5e9,stroke:#2e7d32,color:#14341c
    classDef partial fill:#fff4d6,stroke:#b7791f,color:#513900
    classDef missing fill:#f1f3f5,stroke:#78828c,color:#34404b,stroke-dasharray:5 5
    class G,VM,S,HC,MM,IO,CTX,INTR,S2,HW done
    class P partial
    class DM,LIVE,OTHER missing
```

**容易混淆的两个名称：**

- `hypervisor/dm/` 已有的是 **EL2 内的 UART/console/shell**，不是 Service VM 中的用户态
  Device Model。根目录 `devicemodel/` 仍只有 `.gitkeep`。
- VM0 已在 hypercall 权限模型中被认作 Service VM，但这只是**静态管理角色**，不代表
  VM0 已具备 HSM、设备后端和完整 VM 生命周期控制链。

实现依据：`hypervisor/common/hypercall/hypercall.c`、`hypervisor/common/vm/vm.c`、
`hypervisor/arch/arm64/guest/vm.c`、`hypervisor/arch/arm64/vmexit/vmexit.c`。

## 2. 真正跑起来的拓扑

以下是默认 Linux profile，不把不同 SVM 测试 profile 的 affinity 混在一起：

```mermaid
flowchart TB
    subgraph A["VM0：静态 Service 角色"]
        A0["vCPU0"]
        A1["vCPU1"]
        AM["RAM IPA 0x40000000–0x50000000<br/>backing PA 0x80000000–0x90000000"]
    end
    subgraph B["VM1：普通 Guest"]
        B0["vCPU0"]
        B1["vCPU1"]
        BM["RAM IPA 0x40000000–0x50000000<br/>backing PA 0xc0000000–0xd0000000"]
    end
    R0["pCPU0：本核 runqueue<br/>VM0/v0 与 VM1/v0 轮转"]
    R1["pCPU1：本核 runqueue<br/>VM0/v1 与 VM1/v1 轮转"]
    IDLE["pCPU2 / pCPU3<br/>该 profile 无 guest 候选"]
    TIMER["10 ms 量子 + WFI 让出<br/>固定 affinity，不做迁移"]
    UART["EL2 shell + 物理 UART<br/>切换 VM0 / VM1 的虚拟控制台"]
    A0 --> R0
    B0 --> R0
    A1 --> R1
    B1 --> R1
    TIMER --> R0
    TIMER --> R1
    UART --> A
    UART --> B
    classDef guest fill:#e8f1ff,stroke:#3267a8,color:#17385e
    classDef cpu fill:#e8f5e9,stroke:#2e7d32,color:#14341c
    class A0,A1,AM,B0,B1,BM guest
    class R0,R1,TIMER cpu
```

RAM 区间均为半开区间，每 VM 256 MiB；两者看到相同 IPA，但访问各自不同的 PA。
默认 QEMU 配置保留四个 pCPU，**不能因此说是四个 guest vCPU 各独占一核**。
依据：`hypervisor/common/vm/vm_configs.c:74–95`、
`hypervisor/arch/arm64/board/qemu_virt/board.h`。

## 3. 对象模型与所有权

```mermaid
classDiagram
    class VMConfig {
        vmid
        mem_base
        ram_pa
        mem_size
        vcpu_pcpu
    }
    class VM {
        id
        config
        pause_state
        pause_ack
    }
    class VCPU {
        regs
        arch
        owner
        vcpu_idx
        state
        launched
    }
    class ArchVCPU {
        EL1_context
        FP_SIMD
        vGIC_shadow
        vtimer_shadow
        VTTBR
    }
    class PCPU {
        cur_vcpu
        cpu_id
        online
        idle_window
    }
    class RunQueue {
        slots
        head
        count
        enqueue()
        dequeue()
    }
    class Stage2Tables {
        roots_by_vm_id
        shared_static_page_pool
    }
    VM --> "1" VMConfig : 静态配置
    VM "1" *-- "2" VCPU : 拥有
    VCPU *-- "1" ArchVCPU : 架构状态
    PCPU --> "0..1" VCPU : 当前硬件上下文身份
    PCPU "1" --> "1" RunQueue : 本核调度队列
    RunQueue --> VCPU : 候选引用而非拥有
    VCPU --> PCPU : 固定 affinity
    Stage2Tables ..> VM : 以 id 索引而非内嵌成员
```

图中架构状态按职责归组；`sched_q` 本身无锁，每队列的 `q_lock` 在 `sched.c` 胶水层，
不能把它误读为队列内部自带同步。

最重要的三条理解：

1. **vCPU 状态不等于硬件驻留状态。** `OFF/ON_PENDING/RUNNABLE/RUNNING/BLOCKED`
   描述运行资格；`prev`、`cur_vcpu`、`launched` 另管已经装载的上下文。近期修复已经把
   “LOAD 过程中被 SYSTEM_OFF sweep”与 resident 身份分开，避免回到错误 VM 的上下文。
2. **VM 暂停是额外的准入条件，不是另造 vCPU SUSPENDED 状态。** `RESUME` 不应伪造
   BLOCKED vCPU 的唤醒；CPU_ON 的 ON_PENDING 候选必须保留。
3. **通用层定策略，ARM 层负责寄存器、屏障和通知。** 当前 common 的 `s2_table` 算法
   仍编码 ARM 描述符，ADR-0025 明确接受这一有界决定；x86 stub 只能证明构建边界，不能
   证明所有“通用”数据语义都已跨架构通用。

依据：`hypervisor/include/{vm,percpu,vcpu_state,sched_q}.h`、
`hypervisor/common/sched/sched.c:159–269`、`docs/adr/0019-two-layer-state-division.md`。

## 4. 能力盘点：实现与验收分开记

| 能力 | 当前已经做到 | 验证/完成边界 |
|---|---|---|
| EL2 基础、SMP、Guest 启动 | ARM64 启动、每核状态、PSCI/SMCCC 子集、双 Linux 到 shell | 本轮 Linux gate 通过；不是任意 OS/SoC 的支持声明 |
| 调度与上下文 | 每核 RR、10 ms 抢占、WFI yield/block、跨 VM EL1/vGIC/vtimer/FP-SIMD 上下文 | 共享 pCPU、不合作 guest 与 SYSTEM_OFF 幸存者回归通过；无迁移/负载均衡/通用优先级策略 |
| 中断和时间 | GICv3、vGIC MMIO、SGI、虚拟 UART SPI、虚拟定时器；CNTHP 统一仲裁背景 deadline 与量子 | 针对既定 IRQ/LR 布局与拓扑；不是通用任意设备 IRQ 框架 |
| 管理 ABI | 版本 0.2；VERSION、VM_QUERY、VM_PAUSE、VM_RESUME；caller 从当前 vCPU 获取，VM0 角色检查 | 已有真实 SVM 双 guest 权限/暂停回归；没有 CREATE/DESTROY/内存授权等完整生命周期 |
| 异步暂停/恢复 | 排除 scheduler admission、kick 在运行的目标、恢复 RUNNABLE/ON_PENDING | 旧硬件用例能观察执行间隔，但不是新确认语义的完整硬件 oracle |
| 暂停执行确认 | packed epoch、每 affinity 核安全点 ack、QUERY bit33、重复/竞争/耗尽规则 | **实现及同源 host 342 断言已绿；T3 专用硬件观察与 T4 收口未完成** |
| Stage-2 表管理 | 64 个 4 KiB 表页的静态池，map/unmap/protect，1 GiB/2 MiB/4 KiB 叶粒度 | 是页表页池，不是通用物理内存分配器；无 block split；运行期消费/TLBI 协议未验收 |
| 启动 RAM 授权 | 按真实 Linux/SVM 配置精确建表，拒绝 HV/peer/out-of-range RAM IPA | host 遍历真实配置叶；QEMU 越界 fault + 同核幸存者通过；低地址设备宽映射未收紧 |
| Abort 与启动权限 | 单次 fault 快照、分类后才允许 MMIO、地址/访问有效性标记；fault 只停止当前 vCPU | 专用 profile 的 RO 写拒绝/XN 取指拒绝通过；普通生产 RAM 未因此变成全量 W^X |
| 设备与外部管理链 | EL2 vuart、console、shell、MMIO registry；设备模型复用已有设计记录 | HSM/io_req/用户态 DM/virtio 后端尚无端到端实现；不能把 ADR 当成功能 |
| 其他平台 | x86 构建链接 stub；RK3588 目录占位 | x86 未启动；本轮没有真机、SMMU 或 DMA 隔离验收 |

**不报一个总体百分比：** 静态原型、管理接口、内存安全和设备后端不是等权任务；Linear
当前需求状态也未能读取。用一个百分比会把“代码存在”和“已验收”混成同一种进度。

## 5. 最关键的一条时序：PAUSE 到底保证什么

下图画的是 HEAD 已实现的软件协议；不表示专用硬件观察已经完成。两个 affinity 核是
本图例子，实际确认集合按目标 VM 的静态 affinity 去重。

```mermaid
sequenceDiagram
    participant C as Service VM 控制者
    participant H as hypercall + VM 状态
    participant A as affinity pCPU0 调度循环
    participant B as affinity pCPU1 调度循环
    C->>H: HC_VM_PAUSE target
    H->>H: CAS 发布新 epoch 和 paused
    H->>A: kick
    H->>B: kick
    H-->>C: HC_OK：请求成功，不是全部停住
    A->>A: 回安全点，排除目标 guest entry
    A->>H: release 写本核 ack(epoch)
    B->>B: 回安全点，排除目标 guest entry
    B->>H: release 写本核 ack(epoch)
    C->>H: HC_VM_QUERY target
    H->>H: 双读同代 pause_state，并检查全部 affinity ack
    H-->>C: paused=1 且 exec_quiesced=1（条件满足时）
    Note over C,B: 这是稳定同代次的执行确认观察；不是内存、DMA、TLB、设备资源回收许可
    C->>H: HC_VM_RESUME target
    H->>H: 清 paused，保留 epoch；恢复合格队列候选
    H->>A: 必要的 enqueue + kick
    H->>B: 必要的 enqueue + kick
```

`exec_quiesced` 不是永久租约，也不保证另一个控制者之后不会 RESUME；需要更强生命周期
保证的消费者不能直接据此释放 RAM 或修改正在被其他硬件使用的资源。
依据：`hypervisor/common/vm/vm.c:181–198`、`hypervisor/common/sched/sched.c:78–156`、
[确认协议设计](../superpowers/specs/2026-11-09-hv004-pause-confirmation-design.md)。

## Standards

以下沿用独立 Standards reviewer 的顺序，不与 Spec 轴合并评级。

### S1 · P1：最新确认切片缺独立验收闭环，不是已证实的运行故障

`4f4126c`/`8468926` 已进入当前集成历史，但最新独立暂停报告仍是
[T1 review](2026-11-09-hv004-pause-t1-review.md)，明确只评当时 RED 和候选证明。
[实施计划 T3/T4](../superpowers/plans/2026-11-09-hv004-pause-confirmation.md)
要求专用双核观察、初次 idle/HCR/唯一 kick 证据与独立验收。

**本轮已补跑当前 HEAD 的既有 host/QEMU/Linux 回归，不能再称其“完全未测”。**
但这些回归不能自动补齐尚未实现的专用测试。按 loop 的合入前独立关卡，当前应标为
“确认协议已实现、交付验收仍在进行”，不能直接继承异步暂停或上一切片的验收状态。

### S2 · P2：知识入口和公开注释落后于真实所有权模型

- `README.md:15–18` 仍称四个 pCPU 静态 1:1、没有调度器；源码已是 Linux 2×2-on-2。
- `docs/reference/arm/current-architecture.md:224–237,295–299` 主体仍含历史启动/停核路径，
  尽管页首补丁段已描述部分新行为。
- `hypervisor/arch/arm64/vgic/vgic.h:66–69` 仍说 `vgic_save` 无调用者、restore 不支持运行期
  调度，而 `arch/arm64/guest/vm.c:178–242` 正在调用二者保存/恢复上下文。
- `vm_configs.c` 的 B1 限制、guest DTS 的物理 UART 直通/未实现 GIC 注释也属于同类漂移。

这不是排版问题：错误的调用契约会让后续实现重新采用错误的硬件状态假设。违反
`docs/README.md` 对 reference 随实现演进的约定；建议限定为事实与契约纠偏，不启动新重构。

### S3 · P2：host 增量构建缺头文件依赖，可运行旧 scheduler 测试

`Makefile:345–350` 的 `sched_test` 编译真实 `vm.c/sched.c`，却不依赖承载 `vm_pause` /
`vm_resume` 内联实现的 `hypervisor/include/vm.h`；host 编译选项也没有自动头文件依赖。

本轮非侵入复现：

```sh
make -n -W hypervisor/include/vm.h host-test
```

dry-run 会重新编译 `pause_confirmation_test` 和 `hypercall_test`，但直接执行已有
`build/host/sched_test`，不重编译。头文件单独变化时，这个子测试存在增量假绿风险。
**不是所有 host 测试都失效，也不否定本轮 `make -B host-test` 的结果。**
建议只补齐受影响依赖或采用已有依赖生成模式，不扩建测试框架。本轮不修改 Makefile。

## Spec

以下沿用独立 Spec reviewer 的顺序；与 Standards 有交集，但两轴计数不合并。

### R1 · P1：确认协议 T3 专用验收未纳入此 HEAD，整片尚不能接受

[确认设计](../superpowers/specs/2026-11-09-hv004-pause-confirmation-design.md)
第 131–134、174–200 行要求首次无 timer 核的唯一 kick→同代 ack、三个固定场景各三轮，
以及同一 HOLD 阶段内的独立进度观察。

源码已有安全点和 entry 门（`common/sched/sched.c:121–135,176–265`）；但
`tests/svm/cases/hcall.c:278–302` 仍只核对 bit32，`Makefile:552` 没有专用确认目标。
既有 QEMU/Linux 回归不能独立证明 bit33 的硬件保证，尤其不能排除唯一通知丢失，
或测试把全机停顿错认成目标暂停。这里缺的是批准设计要求的证据，不是本轮重现的运行错误。

### R2 · P2：T4 契约与证据收尾未完成

[计划 T4](../superpowers/plans/2026-11-09-hv004-pause-confirmation.md) 第 55–58 行要求
最终独立验收、补充 ADR 与架构同步。`docs/adr/0023-vm-pause-is-a-scheduling-predicate.md:20–35`
仍描述 `bool paused`、只 kick RUNNING；HEAD 已改为 packed epoch、全 affinity kick 和 ABI 0.2。
这部分应作为本片尚待完成的交付，而不是让读者自行从提交历史拼出新契约。

**语义核对没有发现新的确定性反例：** QUERY 的双读满足“稳定同代、全部 affinity ack”的
限定语义；低位 online 数不是整个返回字的原子快照。执行确认不是租约，也不授权资源回收。
启动 S2 构建/失效并未实现运行期目标 VMID 协议，但这是原设计明确限定的范围，不新增报成 bug。
HCR 路由修订有明确批准记录，未发现本区间未经记录的功能扩张。

**证据版本纪律：** reviewer 另核对过本地暂存的 T2 独立材料；其他代码版本的 T3/T4 产物
不能迁移为本 HEAD 的验收。本报告以锁定源码和本轮实际运行结果为准。

## 6. 这几天的开发 loop：有效，但最后一个环节跟不上

```mermaid
flowchart LR
    A["锁范围与时间盒<br/>spec / ADR / plan"] --> B["独立架构关卡①"]
    B --> C["生产同源行为 RED"]
    C --> D["最小 GREEN 实现"]
    D --> E["独立测试专家<br/>对抗场景 / 坏实现判红"]
    E --> F["关卡②<br/>review + 完整回归"]
    F --> G["发布闭环<br/>报告 / 当前架构 / Linear"]
    E -->|找到反例| C
    F -->|不通过| C
    D -. 当前暂停确认已到此及 host 扩展 .-> P["确认协议 T2<br/>专用 T3 / T4 待闭合"]
    G -. 目前较弱 .-> W["旧入口未更新<br/>阶段与验收状态容易混淆"]
    classDef good fill:#e8f5e9,stroke:#2e7d32,color:#14341c
    classDef warning fill:#fff4d6,stroke:#b7791f,color:#513900
    class A,B,C,D,E,F good
    class G,P,W warning
```

### 有效性：能从历史看到反例改变了实现

| 时间 | 实际能力变化 | 可定位证据 |
|---|---|---|
| 11-05 至 11-06 | 修复跨 VM SYSTEM_OFF 后的 vGIC active priority、resident 身份和 OFF 竞态；补另一 pCPU 幸存者检测 | `e4dbf7b`、`df21f67`、`f6a2df7`；11-05/06 回归与复验报告 |
| 11-07 | 从依赖 Guest 让出的轮转推进到 10 ms 抢占；双 Linux 门禁自动化且校验镜像哈希 | `28a832a`、`a93e998`、`8f0fee0`、`6d119bc` |
| 11-08 | 角色检查 ABI、异步 pause/resume、表页池与精确初始 RAM 授权 | `f4a4dbf`、`6be13bf`、`bb88d09`、`83b8ddf`、`9147a9f` |
| 11-08 至 11-09 | Abort 分类/启动权限；独立测试抓出日志假阳性，checker 再修再验 | `6b8c47d`、`84f0b72`、`b5a76b8`、`743ffcf`、`5db4244` |
| 11-09 | 补 first-idle host IRQ 路由基线，推进 pause epoch 确认与生产路径交错测试 | `5eee8fd`、`4f4126c`、`8468926`；尚不能记专用硬件验收完成 |

86 笔提交中，25 笔触及生产代码、37 笔触及测试、43 笔触及文档、21 笔触及构建/脚本，
**分类有重叠，不能相加**。数量不是质量指标；更有意义的是 host 测试编译生产源文件、
独立测试能推翻“看起来通过”的日志、硬件失效不再一律停整个 pCPU。

### 架构上做对的事情

- **深度够、接口相对小：** `hypercall_dispatch` 集中身份/权限，`s2_table` 集中描述符
  算法，`mmio_bus_dispatch` 集中设备分发；调用者不用重复实现这些规则。
- **硬件所有权更清楚：** resident 与运行资格分层；`el2_timer_rearm` 是 CNTHP 的唯一
  编程点；vGIC/EL1/FP 状态在架构层切换，而不是散入通用调度策略。
- **验收不再只看“启动打印了”：** 已有非合作抢占、另一 pCPU 幸存者、真实 RAM 越界、
  RO/XN 拒绝、完整 raw fault 事件与 checker 自测。
- **有明确不做什么：** 内存表 API 不暗示 runtime TLBI，执行确认不暗示资源静止，
  x86 link-check 不暗示能启动。应把这种边界纪律贯彻到 README 和发布标签。

### 本次审查裁定，而非新路线图

1. 保留已证明的进展，不因入口文档落后而把项目误判回“无调度器原型”。
2. 最新 pause confirmation 按**已实现、未完成专用验收**理解；不以本次总体 review 关闭全项。
3. 文档事实纠偏和增量依赖问题是有界维护项，不新增一轮“先全部重构干净”的前置阶段。
4. 不把静态页表接口、Service 角色或 DM 设计文档计作完整运行期管理链的完成度。

## 7. 本轮重新执行的验证

代码快照始终为 `3be19d3`。环境：Arm GNU Toolchain 13.3.Rel1，QEMU 9.2.4。
初次 `make test` / `make test-linux` 均因编译器未加入 PATH 在 Makefile 解析阶段退出 2，
**没有启动测试**；补齐本机已有工具链 PATH 后重新执行，未修改源码或工具链配置文件。

| 命令 | 本轮结果 | 证明范围 |
|---|---|---|
| `make host-test` | exit 0 | 当前可用二进制的测试运行 |
| `make -B host-test` | exit 0 | 强制重编译同源 host 测试，排除本轮头文件增量遗漏影响 |
| `make test` | exit 0 | 4 个非 QEMU 检查 + 15 个 QEMU 目标 / 18 次启动 |
| `make test-linux` | exit 0 | 镜像 sha256、自测解析器、双 VM 双核启动、控制台、VM1 关机后 VM0 双核 timer 继续 |
| `make -n -W hypervisor/include/vm.h host-test` | exit 0，暴露 S3 | 仅检查依赖调度；没有修改头文件或运行伪变异 |

承重输出：

```text
pause_confirmation PASS (342 assertions, 0 failed)
data_abort_test: 581 assertions, 0 failures
scheduler PASS (60 assertions)
state race PASS (500000 rounds)
hypercall PASS (57 assertions)
s2 table PASS (108 assertions)
stage2_build: 21061 assertions, 0 failed
stage2_build: 20047 assertions, 0 failed
check_s2perm_output: 80 checks, 0 failures
boot/topology/console: PASS
survivor timers: (330, 205) -> (715, 606); console: PASS
Linux XVM PASS
```

没有声称 clean 全量硬件重建、压力长跑、性能基准、真机、DMA/SMMU 或新暂停专用 QMP 场景
通过；本轮没有运行它们。现有全套门禁通过不消除其测试范围之外的缺口。

## 8. 交付与限制

- 本次只新增总体 review 和派生图，不改生产代码、用户 `.pi/`、`scripts/plugctl.sh`
  或 RK3588 文件；不提交、不 push。
- 图的源文件是本文 Mermaid 代码块；五张图已用 Mermaid CLI 11.16.0 实际渲染通过。SVG 是派生展示，后续修图应改源而非独立维护两份事实。
- 原始门禁日志保留在本轮本地临时目录，未作为可移植附件入库；本文记录命令、源码快照、退出码和关键输出。
- Linear 同步未完成：本轮访问 Linear MCP 返回 HTTP 401，当前会话没有可用认证；未读取、更新或关闭任何 issue。
- 本文仅记录本地代码与实际门禁证据，不宣称 Linear issue 已关闭，也不重写 Linear 路线图。

**双轴汇总：Standards 3 项，最高为 P1 验收闭环缺口；Spec 2 项，最高为 P1 专用硬件证据缺失。两轴有重叠，不将其相加成 5 个独立缺陷。**
