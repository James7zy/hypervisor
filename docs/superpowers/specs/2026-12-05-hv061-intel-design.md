# MSI 直通/Intel：VT-d 的 MSI IRTE

**状态**：实现完成，结果见文末。
**时间盒**：6 小时（2026-12-05 14:00 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**设计依据**：[ADR-0044](../../adr/0044-msi-passthrough.md)（Accepted）第三节与子票 4；x86 共用部分（主机向量 `0x48 + k`、
`vm_x86.c` 的 `vm_arch_msi_bind` 选 pCPU、MSI 注入）见 [/AMD spec](2026-12-05-hv061-amd-design.md)，vMSI 影子与绑定表见
[/通用 spec](2026-12-05-hv061-common-design.md)。本文只记 VT-d 一侧的取舍。
**架构覆盖**：Intel（`vmx/vtd.c`、`vmx/vtd_tbl.c`）+ x86 接缝的注释（`vendor.h`、`vm_x86.c`）。SVM、ARM、通用层不动。
**ABI**：不变（仍是 1.11）。没有新调用，也没有已有调用的行为变化：`HC_VM_INJECT_MSI` 在 /AMD 已经对 VMX 可用。
**风险**：R3（隔离：VT-d 上设备的中断第一次经 hypervisor 填的 IRTE 送进 guest）。

## 目标

子票原文（契约）：

- `x86_iommu_msi` / `x86_iommu_msi_clear` 的 VT-d 实现：IRTE 下标 24 + k（0–23 是 I/O APIC 引脚）、SVT / SID 按设备的 BDF 校验、
  可重映射格式的 MSI 地址 / 数据交回通用层（handle 15 位，含 handle[15] 的编码，SHV = 0）；清除写 P = 0 并失效中断项缓存，顺序与已有的引脚 IRTE 一致。
- 保留 /通用 的启动自检 `pt_dma_msi_sid`：handle 20 与 0x80 仍被挡（0x26 / 0x22）。

验收：IRTE 与地址编码的 host 测试（15 位 handle）；`vmx-pt` 的 edu MSI 正例（照 /AMD 在 `pt1.S` 加的那段，失败位 0x8000，使能中重绑到新向量），
原有反例行保留；`make test-x86-dm X86=vmx` 加上 /AMD 给 SVM 加的“DM 退出后 VM2 里 `edu_dma msi=1` 收到 N 个 MSI”（直接能做则做，否则记缺口）；
VMX 三项全绿；SVM 三项、`make test`、`make test-linux` 不回退；host-test。变异：IRTE 不置 SVT → 反例（0x26）一行消失 / gate 失败；
handle 编码错 → 正例失败。

## 决定

### D1 编码是 `vtd_tbl.c` 的纯函数，复用引脚的 IRTE 编码

`vtd_ir_msi(irte, apic_id, vector, idx, sid)`：IRTE 交给已有的 `vtd_ir_ioapic`，传一个“fixed、物理、边沿、高有效、不屏蔽、向量 `vector`、
目标 `apic_id`”的 RTE——两者的 IRTE 字段完全相同（P、DLM 000、DM 0、TM 0、V、xAPIC DST 在 47:40；高 64 位 `SID` | `SVT` = 01、`SQ` = 00），
不另写一份位操作。返回值是设备要发的地址：`0xFEE00000 | handle[14:0] << 5 | 1 << 4 | handle[15] << 2`，`SHV` = 0，所以数据是 0。
`vtd_ir_ioapic` 返回的 RTE 丢弃。

k 最大 63，handle = 24 + k ≤ 87，handle[15] 实际总是 0；host 测试仍用 0x8000、0xFFFF 覆盖第 15 位（子票要求），也覆盖越界的
`vector` / `apic_id` 不会漏进别的字段。

### D2 `x86_iommu_msi`：IRTE 24 + k，只给已接上的设备

- 句柄 `IRT_MSI + k`，`IRT_MSI` = `IOAPIC_PINS_MAX`（24）；`_Static_assert(IRT_MSI + X86_MSI_VECS <= IRT_N)`（88 ≤ 256，一页 IRT 不用变）。
  ADR-0044 的“槽号 k 就是物理句柄”：没有分配器。`idx` 不用（AMD 用它作本设备表的下标；VT-d 的表是全局的，用 k）。
- **只给上下文项 P = 1 的设备写**（`ctx_tbl[bus][devfn]` 的 P 位），否则返回 -1。与 AMD-Vi“从 DTE 找到本设备的表才写”对称，
  满足 `vendor.h` 的约定（没接上就 -1）。生命周期保证解绑在 `iommu_release` 之前（ADR-0044 Consequences 的释放顺序），
  所以这里读上下文项不需要拿 `iommu_lock`；这只是纵深防御。
- 写顺序与 `x86_iommu_rte` 相同：先高 64 位（`SID` / `SVT`），编译器屏障，再一次 64 位原子存储写低 64 位（P、向量、目标），`clflush`，
  `inval_iec`（全局 IEC + wait，在 `qi_lock` 下）。重绑同一个槽时高 64 位的值不变（槽 k 在绑定存续期间只属于一个 (VM, BDF, idx)），
  IOMMU 看到的低 64 位要么是旧的要么是新的（ADR-0044 第 3 条，不需要 cmpxchg16b）。设备里的消息只由 k 决定，重绑返回同样的地址 / 数据，
  /通用 本来也只在第一次绑定时写设备。
- `x86_iommu_msi_clear`：先原子写低 64 位为 0（P = 0，挡住），屏障，再清高 64 位，`clflush`，`inval_iec`——与 `iommu_arch_detach`
  “P = 0 先”的顺序相同。不核对 BDF：槽与 BDF 的对应由 `ptdev.c` 保证。
- 锁序不变：`ptdev_lock` → `qi_lock`（叶子），与 `x86_iommu_rte` 相同。`irt[]` 的写只有 `x86_iommu_rte`（引脚 0–23，VM 创建时）和这里
  （24–87，`ptdev_lock` 下），下标不相交。

### D3 启动自检与反例不变

- `pt_dma_msi_sid` 发的 handle 20（引脚 20 的 IRTE，SID = I/O APIC → 0x26）与 0x80（128 > 87，永远没有 IRTE → 0x22）不受影响。
- `pt_dma_msi`（步骤 4，释放后的设备发 handle 0x40）：0x40 = 24 + 40，是槽 40 的 IRTE；启动自检时还没有任何绑定，这一项 P = 0，
  照样被挡（期望行 `its MSI blocked` 不变）。**handle 24 + k 只在绑定期间是真表项**，自检的注释写明了这一点。
- guest `pt1` 的 DMA 伪造 handle 0x80（`dev 0xffff`）不变。

### D4 gate

- **`vmx-pt` 正例**：`pt1.S` 的 MSI 段（0x51 收到一次；使能中改成 0x52，只改 IRTE、设备不动，0x52 收到一次、不来第二次；期间 INTx 不变；
  最后关 MSI；失败位 0x8000）从 `#else`（只在 AMD-Vi 构建）挪到 `#endif` 之后，两个后端都跑。VT-d 构建先做 0x4000 的伪造反例，再做正例。
  期望的 `x1` 不变（`0x1000000010000ed`）。
- **`test-x86-dm X86=vmx`**：去掉 `run_x86_dm_test.py` 里两处 `if not vmx`，DM 退出后 `edu_dma msi=1` 的 4 个 MSI 在 VMX 上同样检查。
  QEMU 的设备 MSI（`msi_send_message`）带请求方 ID，经 `intel-iommu` 的 IRTE 查表与源校验；`kernel-irqchip=split` 下由 QEMU 的 IR 翻译后交给 KVM。
- x86 Linux gate 不变（没有 IOMMU，没有直通表；与 /AMD D7 的决定相同）。

## 时序

```mermaid
sequenceDiagram
    participant G as guest vCPU（pt1 / Linux edu_dma）
    participant V as pci_vdev（vMSI 影子）
    participant P as ptdev.c（ptdev_lock）
    participant X as vm_x86.c bind
    participant T as vtd.c x86_iommu_msi
    participant E as vtd_tbl.c vtd_ir_msi
    participant Q as VT-d（IRT、IEC，qi_lock）
    participant D as edu
    participant H as x86_irq（pCPU）
    G->>V: 写 MSI 地址 0xFEE00000 / 数据 0x51 / Enable
    V->>P: ptdev_msi_set(m, bdf, 0, addr, data)
    P->>X: vm_arch_msi_bind(m, bdf, 0, k, addr, data)
    X->>T: x86_iommu_msi(bdf, 0, k, apic_id, 0x48 + k)
    T->>T: 上下文项 P = 1？否则 -1
    T->>E: vtd_ir_msi(e, apic_id, 0x48 + k, 24 + k, bdf)
    E-->>T: IRTE（SVT 01、SID = bdf）+ 地址 0xFEE00010 | (24 + k) << 5
    T->>Q: irt[24 + k] 高 64 位，再低 64 位（P 最后）；clflush；IEC + wait
    T-->>P: (地址, 数据 0)
    P-->>V: 1（新槽）
    V->>D: 写物理地址 / 数据 0，置物理 Enable
    D->>Q: MSI 写（requester ID = bdf，handle 24 + k）
    Q->>Q: IRTE P、SID 相符
    Q->>H: 主机向量 0x48 + k 到目标 pCPU
    H->>P: ptdev_msi_irq(k) → vm_arch_inject_msi（guest 的 0x51）
    G->>V: 数据改成 0x52（使能中）
    V->>P: ptdev_msi_set：同一槽 k
    P->>T: 只重写 irt[24 + k] 的低 64 位（值不变），IEC；设备不动
    Note over Q: 伪造：handle 20（SID = I/O APIC）→ 0x26；handle 0x80（无项）→ 0x22
```

```mermaid
classDiagram
    direction LR
    class vm_x86["vm_x86.c（/AMD 已有）"] {
        vm_arch_msi_bind()：x86_msi_pcpu + x86_iommu_msi
        vm_arch_msi_unbind()：x86_iommu_msi_clear
    }
    class vendor["vendor.h 接缝"] {
        x86_iommu_msi(bdf, idx, k, apic_id, vector, *addr, *data)
        x86_iommu_msi_clear(bdf, idx, k)
        x86_iommu_rte(pin, rte)
    }
    class vtd["vmx/vtd.c"] {
        irt[256][2]：0–23 引脚，24 + k MSI 槽
        ctx_tbl：上下文项 P 即已接上
        qi_lock、inval_iec()
        x86_iommu_msi / _clear（新）
        x86_iommu_rte（已有）
    }
    class vtd_tbl["vmx/vtd_tbl.c（host 测试）"] {
        vtd_ir_ioapic(irte, rte, idx, sid)（已有）
        vtd_ir_msi(irte, apic_id, vector, idx, sid)（新）
    }
    class amd["svm/amd_iommu.c（/AMD）"] {
        每设备 IRT 第 idx 项
    }
    vm_x86 --> vendor
    vendor <|.. vtd
    vendor <|.. amd
    vtd --> vtd_tbl
    vtd_tbl ..> vtd_tbl : vtd_ir_msi 复用 vtd_ir_ioapic
```

## 设计模式检查（GoF，对照 ADR-0044）

- **复用 Bridge**：`vendor.h` 的 `x86_iommu_msi` 接缝在 /AMD 已建好，VT-d 只是把拒绝的桩换成实现，`vm_x86.c` 不动。
- **复用已有编码**：`vtd_ir_msi` 把 MSI 适配成一个 RTE 交给 `vtd_ir_ioapic`（Adapter 的形状，只是一行函数调用），IRTE 的位定义只有一份。
- **形状沿用**：IRT 写入顺序、`clflush`、`inval_iec`、`qi_lock` 与 `x86_iommu_rte` 完全相同；“槽号即句柄”同 HV-028/Intel-IR 的“handle = 引脚号”。
- **放弃**：
  - **IRTE 分配器**（ACRN `alloc_irtes` 位图）：ADR-0044 已决定槽号 k 即句柄。
  - **按 index 失效**（ACRN `dmar_invalid_iec(unit, idx, 0, false)`）：沿用 HV-028/Intel-IR 的全局 IEC；绑定只在 guest 配置 MSI 时发生，不热。
  - **单独的 BDF → 槽表或在 clear 里核对 SID**：`ptdev.c` 已经按 (VM, BDF, idx) 管槽，再记一份就要保证一致。
  - **Strategy / 运行期 ops 表**：一个镜像一个 IOMMU（ADR-0032）。

## 与参照的差异

| 参照 | 做法 | 这里 |
|---|---|---|
| ACRN `vtd.c` `dmar_assign_irte` | 位图分 IRTE（或沿用 entry 已有的 index），置 `SVT` = 01、`SID` = 设备 BDF、P，一次结构赋值写 128 位，`iommu_flush_cache`，按 index 失效 IEC | 句柄 = 24 + k，不分配；高 64 位先、低 64 位（含 P）后一次 64 位存储；全局 IEC |
| ACRN `assign.c` `ptirq_build_physical_msi` | IRTE 逻辑目标（pCPU 掩码）、`RH` = 1、投递模式随 guest；设备消息 `intr_format` = 1、`shv` = 0、`intr_index_high/low`、数据 0 | 物理目标（单个 pCPU）、fixed；设备消息相同（可重映射格式、SHV = 0、数据 0） |
| ACRN `dmar_free_irte` | 清整项、按 index 失效、归还位图 | P = 0 先、再清高 64 位，全局 IEC；没有位图 |
| Xen `vtd/intremap.c` `msi_msg_to_remap_entry` | 每 MSI 一项，可多消息（SHV），`SVT` / `SQ` 按设备与桥别名设置 | 单消息；`SVT` = 01、`SQ` = 00，不处理桥别名（ADR-0044 Consequences） |
| /AMD（本项目） | 每设备 IRT，下标 idx，设备消息数据 = idx | 全局 IRT，下标 24 + k，设备消息靠地址里的 handle，数据 0 |

## C 编码规范（ACRN 指南）的例外

- **C-FN-16**（一个函数里不混用 C 与汇编）：`x86_iommu_msi` / `_clear` 里的编译器屏障 `__asm__ volatile("" ::: "memory")`，
  与 `x86_iommu_rte`、`iommu_arch_attach` 已有的写法相同；它不生成指令，只约束 IRTE 两半的存储顺序。
- **C-FN-20**（至多 6 个参数）：`x86_iommu_msi` 有 7 个参数，签名是 /AMD 定的接缝（与 `vm_arch_msi_bind` 同形），本片只实现不改签名。
- 其余按指南：单一出口；`vtd_ir_msi` 丢弃 `vtd_ir_ioapic` 的返回值时显式 `(void)`（C-FN-17）；`__atomic_store_n` 是 GCC 内建，
  沿用 `amd_iommu.c` 的写法，保证一次 64 位存储。

## 测试

- host（`make host-test`）：`vtd_test` 的 `test_ir` 加 MSI 三组：槽 3（handle 27）的 IRTE 各字段与地址；handle 0xFFFF（第 15 位进地址第 2 位、
  14:0 进 19:5）且越界的 `vector` / `apic_id` 不漏位；handle 0x8000 只置第 2 位。
- QEMU：`vmx-pt` 的 `x1` 不变（0x8000 正例通过）且三行 `interrupt blocked` 不变；`test-x86-dm X86=vmx` 的 DM 退出后 MSI 一行。

## 结果

基线 develop 8557765（/AMD 合入），日志在 `hv-artifacts/h337/logs/`。没有新镜像：x86 gate 用合入时换好的 initramfs（`8767a39a…`），
`tests/x86-linux-gate.sha256` 不变。

| gate | rc | 证据 |
|---|---|---|
| `make host-test` / `make` / `make dm` / `make -s dm-x86` | 0 / 0 / 0 / 0 | `vtd PASS (59 assertions)` |
| `make test-x86 X86=vmx` | 0 | 11 个场景 PASS；`vmx-pt` 的 `x1=0x1000000010000ed`（0x8000 正例通过）与 `0x2010000010000ed`；三行 `interrupt blocked`（0x14 / 0x26、0x80 / 0x22、0xffff / 0x22）照旧 |
| `make test-x86-dm X86=vmx` | 0 | `HV-061: after the DM's exit, edu_dma msi=1 in VM2: 4 MSIs on its PCI-MSI row (remapped through a VT-d IRTE checked against 0:6.0)` |
| `make test-x86-linux X86=vmx` | 0（重跑） | `x86 Linux PASS (VMX)`，`hcver 0x1000b`（ABI 1.11 不变）。第一次 rc 2：hypervisor 的 `VMX: launching VMID=3` 一行接在 `GATE_44_END:0` 后面（串口交错，测试脚本的既有竞争，另一张票在查；这个 gate 没有 IOMMU，不经本片代码），重跑 |
| `make test-x86`（SVM） | 0 | 11 个场景 PASS，`pt-msi ... blocked` 不变 |
| `make test-x86-dm`（SVM） | 0 | DM 退出后 4 个 MSI（AMD-Vi） |
| `make test-x86-linux`（SVM） | 0 | `x86 Linux PASS (SVM)` |
| `make test` | 0 | 唯一一行 `service reported quiescence FAIL` 是既有的负向 oracle |
| `make test-linux` | 0 | `Linux XVM PASS` |

变异（在 `hv-artifacts/h337/mut` 的副本里做，原文件已还原）：

| 变异 | host 测试 | `vmx-pt` |
|---|---|---|
| `vtd_tbl.c` 的 `IRTE_SVT_SID` 改成 0（引脚与 MSI 的 IRTE 都不设 SVT） | FAIL | FAIL：`handle 0x14 reason 0x26` 一行消失 |
| `vtd_ir_msi` 的 handle 左移 4 位而不是 5 位 | FAIL | FAIL：`x1=0x1008000010000ed`（0x8000），hypervisor 记 `dev 0x20 handle 0xc reason 0x22` |

只去掉 MSI IRTE 的 SVT（引脚的保留）在 QEMU 上看不出来：没有别的请求方会发 handle 24 + k（edu 的 DMA 伪造不带 SID，见调试笔记），
由 host 测试守（`e[1]` 的整字比对）。

## 已知缺口

- **QEMU 验证不到的**：IRTE 缓存与 IEC（QEMU 的 `intel-iommu` 不缓存 IRTE，见 HV-028/Intel-IR D6）；CFI；只有一个故障记录寄存器。
  漏发 `inval_iec` 的变异在 QEMU 上必然通过，没有跑。真机上要单独核对。
- **物理目标不随 vCPU 迁移**、**逻辑目标取 vCPU0 的 pCPU**、**MSI 不受 `HC_VM_IRQ_THROTTLE` 节流**：与 /AMD 相同（ADR-0044 Consequences）。
- **桥后设备的别名（SVT = 10）、多消息 MSI、posted interrupt、x2APIC（EIME）**：ADR-0044 不做。
- **MSI-X 端到端**：与 /AMD 相同，x86 Linux gate 没有 IOMMU 与直通表，只有 host 测试。
