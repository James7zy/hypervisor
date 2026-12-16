# HV-028/Intel-IR：VT-d 中断重映射，挡住直通设备的 MSI

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。
**Linear**：H-321（HV-028/Intel-IR）；前置 H-319（[HV-028/Intel spec](2026-12-04-hv028-intel-design.md) D7 的缺口）。
**时间盒**：8 小时（2026-12-04 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：Intel（`hypervisor/arch/x86/vmx/vtd.c`、`vtd_tbl.c/.h`）；x86 公共层 `common/ioapic.c` 与接缝 `common/vendor.h`
各加一处调用 / 声明；AMD 的 `svm/amd_iommu.c` 加一个原样返回的实现。arm64 与 `common/mm/iommu.c` 不改。
**ABI**：不变。**风险**：R3（中断隔离、IOMMU 表与失效）。

## 目标

ADR-0043 要求“分给 VM 的设备不能发 MSI”。VT-d 上设备对 0xFEExxxxx 的写是中断请求，不经二级页表；没有中断重映射（IR）时按兼容格式
直接送达，guest 可以让自己的设备向任意 pCPU 发任意中断（包括 NMI）。本票：

1. 开 IR：中断重映射表（IRT）、`SIRTP`、`IRE`，兼容格式中断被挡（`CFI` = 0）；IRTE 缓存用已有的队列失效（IEC 描述符）。
2. hypervisor 自己依赖、经过这个单元的中断照常工作：物理 I/O APIC 的 RTE 改成可重映射格式，每个引脚一个 IRTE。
3. 直通设备的 MSI 没有 IRTE，被挡并记为 fault，语义同 AMD-Vi 的 `IntCtl = 00b`。不做 MSI 直通。
4. gate：`vmx-pt` 加反例——guest 打开 edu 的 MSI 并触发中断，被挡，fault 行写进 expect。
5. 关闭缺口：改 ADR-0043 的修订说明，去掉 `vtd.c` 的 `shortcut:`。

不在范围：posted interrupt、MSI 直通、x2APIC（EIME）模式、HPET。

## hypervisor 经过 VT-d 的中断有哪些（盘点）

在 x86 树里查过所有写 I/O APIC RTE 和 MSI 的地方：

| 来源 | 位置 | 经过 VT-d？ | 处理 |
|---|---|---|---|
| I/O APIC 引脚（直通 INTx，如 edu 的 GSI 20；HV-037 DM 拉起的 VM2 的 edu） | `ioapic.c` 的 `x86_ioapic_route`（`vm_arch_ptdev_bind` 调用），`mask` 只翻转 bit 16 | 是 | 路由时写 IRTE，RTE 改为可重映射格式 |
| I/O APIC 初始化（所有引脚屏蔽） | `x86_ioapic_init`（`smp_init`，早于 `x86_iommu_init`） | 屏蔽的兼容格式 RTE 不产生请求 | 不变 |
| COM1（IRQ 4） | 不路由，`uart_16550.c` 100 Hz 轮询 | 否 | 不变 |
| LAPIC 定时器、IPI | LAPIC 本地 | 否 | 不变 |
| VT-d 自己的 fault 事件 MSI | `FECTL.IM` = 1，轮询 | 否（重映射硬件自己的中断不经重映射，而且被屏蔽） | 不变 |
| hypervisor 自己编程的 MSI | 无（`grep` x86 树） | — | — |

## 决定

### D1 启用顺序与 CFI

`enable()` 在原有步骤（关 TE / QIE / IRE，建根表，SRTP，开 QI，全局失效）之后：

1. 关 `CFI`（与 TE / QIE / IRE 一起，在改表之前）：GCMD 影子由 GSTS 得来，固件留下的 `CFIS` 会被带进影子，所以必须显式清掉并等 GSTS 跟上；
2. IRT（256 项，一页静态内存，全零：每个 handle 都 P = 0）clflush 后写 `IRTA`（`S` = 7，`EIME` = 0，xAPIC 目标）；
3. `SIRTP`，等 `IRTPS`；全局 IEC 失效 + wait；
4. 开 `IRE`，最后开 `TE`。

此时 `ioapic.c` 已经屏蔽了所有引脚（`smp_init` 早于 `x86_iommu_init`），IR 打开时没有 hypervisor 依赖的中断在路上。
`gcmd_set` 等 GSTS 跟随，所以 CFIS 清不掉的单元会停在“全局命令没有完成”上（与其他命令一样打印 `BUG` 并停机）。

### D2 IRTE：只给 I/O APIC，handle = 引脚号，校验源 ID

- 唯一的 IRTE 是 I/O APIC 引脚的，handle 就是引脚号（0–23），不需要分配器；IRT 其余 232 项永远 P = 0。
- 每个 IRTE 设 `SVT = 01`、`SQ = 00`、`SID` = DMAR 里 I/O APIC scope（type 3）给出的源 ID（QEMU 是 `ff:00.0`）：只有 I/O APIC
  能用这些 handle。否则 guest 可以让设备发一个可重映射格式的 MSI，handle 填别的 VM 的 INTx 引脚号，把那个向量送到对方的 pCPU
  （hypervisor 会屏蔽那根线并注入给它的主人）。
- `vtd_ir_ioapic(irte, rte, idx, sid)`（`vtd_tbl.c`，host 可测）：从兼容格式 RTE 取向量、投递模式、目标模式、触发方式、xAPIC 目标
  （RTE 63:56 → IRTE DST 15:8）写 IRTE；返回可重映射格式 RTE：保留向量（I/O APIC 用自己的向量字段匹配 EOI）、触发方式、极性、
  屏蔽位，bit 48 = 1，handle 14:0 在 63:49，handle 15 在 bit 11，10:8 为 0。
- 写 IRTE 先写高 64 位（SID、SVT），再写低 64 位（P、向量、目标），clflush，全局 IEC 失效 + wait。

DMAR 解析因此要记下 I/O APIC scope：个数与源 ID（一跳路径，与 PCI scope 同样的 shortcut；2026-12-16 起多跳也解析，解析不了就拒绝整张表，见 [VT-d 根端口 spec](2026-12-16-vtd-bridge-pt.md)）。`unit_ok` 要求恰好一个
I/O APIC scope（`shortcut:`：认定它就是 `ioapic.c` 用的 MADT 第一个 I/O APIC；板子有多个时，按 enumeration ID 与 MADT 的
I/O APIC ID 匹配）。

### D3 接缝：`x86_iommu_rte`，路由时调用一次

`ioapic.c` 是 AMD / Intel 共用的，所以在 `common/vendor.h`（厂商接缝）加一个后端符号：

```c
u64 x86_iommu_rte(u32 pin, u64 rte);
```

- `x86_ioapic_route` 在拿 `ioapic.c` 的锁之前调用一次，把返回值存进 `rte[]` 再写引脚。`x86_ioapic_mask`（中断到达时屏蔽、guest EOI 时解除）
  只翻转 bit 16，两种格式里这一位相同，所以中断路径上不碰 IRT、不等 IOMMU。
- AMD-Vi：原样返回（I/O APIC 的中断不经重映射；被挡的 DTE 保持 IV = 0，`amdvi_tbl.h`）。
- VT-d：IOMMU 没启用时原样返回（此时 IR 也没开）；启用时写 IRTE，返回可重映射格式 RTE。
- 队列现在有两个使用者：`iommu_arch_*` 钩子（在 `iommu.c` 的表锁下）和 `x86_iommu_rte`（在 `ptdev_lock` 下，VM 创建 / 复位 /
  运行期分配时）。所以 `vtd.c` 加 `qi_lock`，每一批“描述符 + wait”都持有它。它是叶子锁：表锁 → `qi_lock`，`ptdev_lock` → `qi_lock`，
  `qi_lock` 下不再拿别的锁。

放弃：
- **每次 mask / unmask 都经过 IOMMU**：中断路径上要等 IEC 失效，而且 `x86_irq` 在中断处理里调用，不能等队列。
- **把 IRTE 写在 `vm_x86.c` 的 `vm_arch_ptdev_bind` 里**：`vm_x86.c` 是厂商中立的，引脚格式是 `ioapic.c` 的事；放在路由这一处，
  `x86_ioapic_route` 的所有调用方（现在只有 ptdev 绑定）自动覆盖。

### D4 没有 IR 的单元整体不用（fail-closed）

`unit_ok` 的下限加上 `ECAP.IR`：没有 IR 就挡不住 MSI，隔离不成立，与“没有 IOMMU”一样处理——不启用，所有直通被拒绝，打印原因。
ACRN 也要求 IR。QEMU 的 `intel-iommu,intremap=off` 因此不再可用（实测 `ecap 0xf42`，拒绝），gate 全部改为 `intremap=on`。

### D5 fault 上报：中断重映射 fault 单独一行

IR fault（原因 0x20–0x2F）和 DMA fault 共用 fault 记录寄存器，但记录里没有地址：FI 的 63:48 是 handle。`vtd_fault_decode` 加 `intr`
和 `index` 两个字段；`fault_drain` 对 IR fault 打印

```
[hv] VT-d: interrupt blocked: dev 0x20 handle 0x14 reason 0x26 (fault 1)
```

节流与 `iommu_fault` 相同（前 8 次，之后每 1024 次一行），与 `amd_iommu.c` 对“其他事件”的处理同形。没有查归属 VM：`iommu_fault`
的归属查找是给 DMA 的，为一行日志新增 common 接口不值得；`dev` 足以对上 boot 日志里的 `PCI 0:4.0 -> VM1`。

### D6 gate：QEMU 的 `intremap=on` 需要 `kernel-irqchip=split`

- gate QEMU（`hv-artifacts/qemu-ignne-fix`，9.2.4）在 KVM 下接受 `-machine q35,kernel-irqchip=split -device intel-iommu,aw-bits=48,intremap=on`；
  `kernel-irqchip=on`（默认）时 QEMU 拒绝 `intremap=on`。split 模式下 I/O APIC 在 QEMU 用户态，经 VT-d 的 IR 翻译成 KVM 的 MSI 路由，
  LAPIC 仍在 KVM 内核里。
- 只有 q35 + VT-d 的场景改：`make test-x86 X86=vmx` 的 `vmx-pt`（Makefile `X86_VTD_DEVICES` 与 `X86_TEST_MACHINE`），
  `make test-x86-dm X86=vmx`（`run_x86_linux_test.py` 的 `VTD` 映射）。pc 上的场景（vmx、vmx-irq、vmx-pt-absent、
  `test-x86-linux X86=vmx` 等）不变，仍是内核 irqchip。
- QEMU 9.2.4 与规范不同的地方（读源码 `hw/i386/intel_iommu.c` 确认）：
  - **不实现 CFI**：GCMD 的 CFI 位被忽略，`vtd_interrupt_remap_msi` 对兼容格式请求一律放行（`VTD_FR_IR_REQ_COMPAT` 定义了但没有使用）。
    所以 gate 的反例只能用可重映射格式；兼容格式被挡只在真机上成立。
  - **split 模式下 I/O APIC 的请求不带源 ID**（KVM 路由经 `vtd_int_remap`，sid = `X86_IOMMU_SID_INVALID`），IRTE 的 SVT 对 I/O APIC
    不检查；对 PCI 设备的 MSI 检查（edu 的 MSI 带自己的 requester ID）。所以 IOAPIC 源 ID 的正确性只由 host 测试（QEMU DMAR 形状
    解析出 `0xff00`）保证。
  - **没有 IRTE 缓存**：I/O APIC 每次写 RTE 都重算 KVM 路由并重读 IRTE，漏发 IEC 失效看不出来。
  - **只有一个 fault 记录寄存器**，同一源 ID 的 fault 在被清掉之前会被合并：反例两次 MSI 之间隔约 0.7 s（大于 10 ms 的轮询周期）。

### D7 反例：pt1 打开 edu 的 MSI

`pt1.S` 在 INTx 检查之后（仅 `-DVTD` 构建，SVM 的 `pt.txt` 不变），通过配置机制一读 edu 的 MSI capability（0x40，64 位），
地址写成可重映射格式，数据 0，打开 MSI Enable，`sti` 后触发两次：

1. handle 20（0x14）：edu 自己 INTx 引脚的 IRTE，源 ID 不符 → 原因 0x26；
2. handle 0x80：没有 IRTE（P = 0）→ 原因 0x22。

每次之后等约 0.7 s，期间不能有中断到达（失败位 0x4000；若被送达，向量 0x44 会被 hypervisor 当作 GSI 20 注入成 pin 16，`nint` 增加）。
最后关掉 MSI，下一次运行（HSM-009 重建 VM1）的 INTx 检查照常。两次运行各报两行，expect 加：

```
[hv] VT-d: interrupt blocked: dev 0x20 handle 0x14 reason 0x26
[hv] VT-d: interrupt blocked: dev 0x20 handle 0x80 reason 0x22
```

启动行改为 `x86: VT-d at 0xfed90000: on, every requester blocked, interrupt remapping on`。

### D8 GoF 检查

- 复用：**Bridge**（ADR-0032 的编译期厂商接缝 `vendor.h`）：`x86_iommu_rte` 是 `x86_iommu_init` 旁边的又一个后端符号，
  公共层 `ioapic.c` 只依赖声明。也可以看成 **Adapter**：把公共层的兼容格式 RTE 转成本后端需要的形式（AMD 是恒等转换）。
- 复用形状：失效沿用 D2（HV-028/Intel）的“描述符 + wait 描述符 + 自旋”，只多一种描述符；fault 节流沿用 `amd_iommu.c` 的“其他事件”。
- 放弃：
  - **运行期 ops 表 / Strategy 选 IRTE 格式**：一个镜像只有一种 IOMMU（ADR-0032 / 0043）。
  - **IRTE 分配器（ACRN 的位图 `alloc_irtes`）**：只有 I/O APIC 的 24 个引脚，handle = 引脚号足够；MSI 直通建票时再加。
  - **Observer（中断路由变化通知 IOMMU）**：只有一个调用点，直接调用即可。

### D9 C 编码规范（ACRN 指南）

新改的代码按指南写：分支与循环体加花括号（C-ST-02）、`else if` 链以带注释的 `else` 结束（C-ST-04）、无符号常量带 `U`（C-TY-29）、
移位与比较加括号（C-EP-05）、魔数写成具名宏（C-EP-22：`IRTE_P`、`IRTE_SVT_SID`、`RTE_KEEP`、`RTE_REMAP`、`D_IEC_GLOBAL`、`IRT_S`）。
有意不遵守的，与 HV-028/Intel D9 相同：C-CS-03 / 04（4 空格缩进，跟随仓库）、C-CS-18（普通块注释）、C-TY-16 / 17（恒等映射下指针
即物理地址：`pa(irt)`）、一行访问器（`bdf_of`）单行写法。`ioapic.c` 是旧文件，只改 `x86_ioapic_route` 的几行，跟随它原有的写法
（无花括号的单行 `if`），不为达标重排。

## 与参照的差异

- **ACRN `arch/x86/vtd.c`**：同样 legacy 模式、QI、IRTE 设 SVT = 01 + I/O APIC 源 ID（`ioapic_to_dmaru`）、IEC 失效。ACRN 用位图分配
  IRTE，给直通设备的 MSI 也分配 IRTE（重映射后送给 guest，可选 posted interrupt）；按 index 做 IEC 失效（这里一律全局）；ACRN 不显式
  清 CFI（依赖复位值 0），这里显式清并等 GSTS。
- **Linux `intel_irq_remapping.c`**：开 IRE 后清 CFI 并检查 CFIS（CFIS 仍为 1 时警告“vulnerable to IRQ injection”）；I/O APIC / HPET 的
  IRTE 按 DMAR scope 设源 ID（`set_ioapic_sid`）；设备 MSI 走重映射。这里没有设备 MSI。
- **Xen `drivers/passthrough/vtd/intremap.c`**：`iommu_intremap` 默认开，I/O APIC 的 RTE 写入被拦截并改写成可重映射格式（`io_apic_write_remap_rte`），
  guest MSI 经 IRTE 重映射给直通设备用。这里的 I/O APIC 只有 hypervisor 自己写，所以在路由处一次性转换，不需要拦截。
- **KVM / VFIO**：KVM 自己不管 IR，由宿主 Linux 的 IR 加 VFIO 为 guest MSI 分配 IRTE（可选 posted）。

## 时序

```mermaid
sequenceDiagram
    participant C as cpu_arch_init
    participant D as vtd.c
    participant T as vtd_tbl.c
    participant H as VT-d 单元
    participant P as ptdev.c / vm_x86.c
    participant A as ioapic.c
    participant IO as I/O APIC
    participant E as edu（VM1 所有）
    C->>A: smp_init → x86_ioapic_init（全部屏蔽，兼容格式）
    C->>D: x86_iommu_init()
    D->>T: vtd_dmar_parse：DRHD、PCI scope、I/O APIC scope（源 ID ff:00.0）
    D->>H: ECAP 要求 QI + IR；关 TE / QIE / IRE / CFI
    D->>H: 根表、SRTP、QI、全局失效
    D->>H: IRTA（IRT 全零，S = 7）、SIRTP、IEC 全局失效、IRE、TE
    P->>A: vm_arch_ptdev_bind → x86_ioapic_route(GSI 20, APIC ID)
    A->>D: x86_iommu_rte(20, 兼容格式 RTE)
    D->>T: vtd_ir_ioapic → IRTE、可重映射 RTE
    D->>D: irt[20] 高、低 64 位，clflush；qi_lock 下 IEC 失效 + wait
    D-->>A: 可重映射 RTE（handle 20）
    A->>IO: 写 RTE（高半、低半）
    IO->>H: INTx：handle 20，源 ID ff:00.0
    H-->>C: 向量 0x44 → x86_irq → ptdev_irq → VM1
    E->>H: guest 编程的 MSI（handle 20 或 0x80，源 ID 0:4.0）
    H-->>H: SID 不符（0x26）/ IRTE 不存在（0x22）：丢弃，记 fault
    D->>H: fault_drain（10 ms 轮询）读记录
    D->>D: printk “VT-d: interrupt blocked …”
```

```mermaid
classDiagram
    direction LR
    class vendor_h["common/vendor.h（厂商接缝）"] {
        x86_iommu_init()
        x86_iommu_rte(pin, rte)
    }
    class ioapic_c["common/ioapic.c"] {
        rte[]：引脚当前写入的值
        x86_ioapic_route()：经 x86_iommu_rte 一次
        x86_ioapic_mask()：只翻 bit 16
    }
    class vtd_c["vmx/vtd.c"] {
        irt[256]（静态一页）
        qi_lock、ioapic_sid
        x86_iommu_rte()
        enable()：CFI 关、IRTA、SIRTP、IRE
        inval_all() / inval_iec()
        fault_drain()：IR fault 单独一行
    }
    class vtd_tbl["vmx/vtd_tbl.c"] {
        vtd_ir_ioapic()
        vtd_dmar_parse()：n_ioapic、ioapic_sid
        vtd_fault_decode()：intr、index
    }
    class amd["svm/amd_iommu.c"] {
        x86_iommu_rte()：原样返回
    }
    ioapic_c ..> vendor_h
    vtd_c ..|> vendor_h
    amd ..|> vendor_h
    vtd_c --> vtd_tbl
```

## 测试

- host-test `vtd_test`（+14 个断言）：`vtd_ir_ioapic`（GSI 20 → APIC 3 的 IRTE 各字段、可重映射 RTE；屏蔽保留、NMI 投递模式与逻辑目标
  进 IRTE 不进 RTE、handle 15 位在 bit 11）；DMAR 的 I/O APIC scope（QEMU 形状得 `0xff00`；换成 HPET 不计；两个 I/O APIC 计数为 2；
  两跳 I/O APIC 路径拒绝）；IR fault 解码（0x22、0x26 的 handle；0x30 不算 IR fault）。
- host-test `x86_ioapic_test`（+4 个断言）：路由经过 `x86_iommu_rte` 恰好一次，引脚写入的是它返回的值；mask / unmask 保留这个值且不再调用。
- `make test-x86 X86=vmx` 的 `vmx-pt`：见 D6、D7。另外手动跑过一次 `intremap=off`（不在 gate 里）：`VT-d: unit at 0xfed90000 not usable
  (cap 0xd2008c222f0606 ecap 0xf42: needs 4-level, 2 MB pages, queued invalidation, interrupt remapping), no DMA passthrough`，VM1 被拒绝。

## 结果

基于 develop 3d58237，QEMU 都在 flock 下（KVM 的经 `sg kvm`），日志在 `hv-artifacts/h321/`（`gates/` 是整轮 gate，`mut/` 是变异，`logs/`
是 host-test 与单场景运行）。

| gate | rc | 证据 |
|---|---|---|
| `make host-test` | 0 | 78 个 PASS 行，含 `vtd PASS (52 assertions)`、`x86_ioapic PASS (21 assertions)` |
| `make` / `make dm` / `make -s dm-x86` | 0 / 0 / 0 | |
| `make test` | 0 | `ALL PASS`；唯一的 `service reported quiescence FAIL` 是预期反例 |
| `make test-linux` | 0 | `Linux XVM PASS` |
| `make test-x86`（svm） | 0 | 9 个 PASS（`pt.txt` 不变：SVM 的 pt1 不编译反例） |
| `make test-x86-linux` / `X86=vmx` | 0 / 0 | `x86 Linux PASS (SVM)` / `x86 Linux PASS (VMX)` |
| `make test-x86-dm` / `X86=vmx` | 0 / 0 | 两者 `x86 DM PASS`；VMX 的 HV-037 行（实时 VM2 直通 edu 0:6.0，split irqchip + `intremap=on`）照常 |
| `sg kvm -c 'make test-x86 X86=vmx'` ×3 连续 | 0 / 0 / 0 | 每次 9 个 PASS：boot、vmx、vmx-uart、vmx-mmio、vmx-npt、vmx-irq、vmx-lifecycle、vmx-pt、vmx-pt-absent |

`vmx-pt` 的新行：`x86: VT-d at 0xfed90000: on, every requester blocked, interrupt remapping on`；每次运行各一对
`VT-d: interrupt blocked: dev 0x20 handle 0x14 reason 0x26` / `handle 0x80 reason 0x22`（QEMU 同时打印 `invalid IRTE SID (index=20,
sid=32, source_id=65280)` 与 `non-present IRTE (index=128)`）；`done VM1 (x1=0x1000000010000ed)` 与 `(x1=0x2010000010000ed)` 不变：
失败位 0x4000 未置（MSI 没有到达），INTx 经可重映射 RTE 两次到达。

变异（各做一次，确认结果后还原，`git diff` 干净）：

| 变异 | 结果 |
|---|---|
| IRTE 不设 SVT（不校验源 ID） | `vmx-pt` FAIL：handle 20 的 MSI 被送达，`x1=0x1004000010000ed`（0x4000），0x26 那一行缺失；`vtd_test` FAIL |
| IRTE 不设 P | `vmx-pt` FAIL：I/O APIC 自己的中断也被挡（0x22），INTx 检查失败（0x200）——证明 RTE 确实走可重映射格式 |
| 不开 IRE | `vmx-pt` FAIL：两条 fault 行缺失（QEMU 把可重映射格式地址原样当兼容格式送，向量 0 被丢） |
| IR fault 当 DMA fault 报 | `vmx-pt` FAIL：两条 fault 行缺失 |
| `gcmd_set(G_CFI, true)`（等 CFIS 置位） | `vmx-pt` FAIL：QEMU 从不置 CFIS，启动停在全局命令等待 |
| 开 IRE 时 GCMD 带 CFI = 1（不等） | **存活**：QEMU 忽略 CFI（D6），兼容格式被挡验证不到 |
| 写 IRTE 后不做 IEC 失效 | **存活**：QEMU 没有 IRTE 缓存（D6） |
| 路由不经过 `x86_iommu_rte` | `x86_ioapic_test` FAIL |
| `vtd_ir_ioapic` 各字段（SVT 位、RTE 保留位丢极性 / 带上目标、handle 15 位、DST 位置、TM、DLM） | `vtd_test` FAIL |
| IR fault 判定改成“原因 ≥ 0x20” / 不计 I/O APIC scope | `vtd_test` FAIL |
| 两跳 I/O APIC scope 也接受 | `vtd_test` FAIL（第一版测试存活，补了两跳 I/O APIC 路径用例后 FAIL） |

`ECAP.IR` 的检查没有放进 gate：手动 `intremap=off` 一次，单元被拒绝（见“测试”）。

## 已知缺口

- **兼容格式 MSI 被挡只在真机上成立**：QEMU 9.2.4 不实现 CFI（D6），gate 验证不到；`CFI` 写成 1 的变异在 QEMU 上存活。
- **IEC 失效在 QEMU 上验证不到**（D6），漏发的变异存活；真机待验。
- **I/O APIC 的源 ID 在 QEMU split 模式下不被检查**（D6），只有 host 测试保证解析正确；真机上解析错会让直通 INTx 全部被挡（fail-closed，不破坏隔离）。
- 只支持一个 I/O APIC scope（D2 的 `shortcut:`）；HPET 没有 IRTE（hypervisor 不用 HPET 中断）。
- 直通设备只能用 INTx：需要 MSI / MSI-X 的设备（多数 NVMe、网卡）功能上不可用，MSI 直通另建票。
- `x86_iommu_rte` 在 `ptdev_lock` 下等 IEC 失效：另一个 pCPU 上同时到达的直通中断要等这一次失效（微秒级，只在 VM 创建 / 复位 / 运行期分配时）。
- 没有 x2APIC（EIME = 0）：hypervisor 用 xAPIC，APIC ID 超过 255 的机器不支持。
- 只在 QEMU（嵌套 KVM）上验证。
