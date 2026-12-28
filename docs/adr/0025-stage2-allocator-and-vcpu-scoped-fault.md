# Stage-2 表由分配器建，fault 只停 vCPU

> **Status:** Partially superseded：初始 RAM 旧值等价要求由
> [ADR-0026](0026-initial-stage2-ram-authorization.md) 的精确授权检查替代；表池与 fault 裁定保留。
> **Milestone:** H1 / HV-011+HV-012 第一刀（2026-11-08）。
> fault 分流与地址诊断由 [ADR-0027](0027-abort-classification-and-startup-permissions.md) 补充：
> 只有合格 translation 可模拟 MMIO，普通 permission 的 IPA 不保证有效；下文保留第一刀记录。

## 背景

`mmu/stage2.c` 原来是**两张硬编码静态表**：设备 2 MB 块、RAM 1 GB 块、GICD/GICR 与 PL011
靠"置无效"打洞，没有分配器、没有映射 API、没有 TLB 维护、没有权限位。要加一个设备、改一段
内存属性、做只读页，只能改常量。

更严重的是失败模式：**未处理的数据异常走 `vmexit.c` 的 `default:` → `cpu_arch_halt()`**。
共享 pCPU 上，一个 guest 摸到未映射 IPA 就把整核停死，另一个 VM 一起陪葬。

## Decision

1. **4 KB 表页静态池 + 纯逻辑映射 API**：`s2_pool_init/alloc/free` 与
   `s2_map/s2_unmap/s2_protect` 放在 `s2_table.c`（2026-11-27 从 `common/mmu/`
   迁至 `arch/arm64/mmu/`，因为描述符格式是 ARMv8-A 专有；host 测试直接编译该
   asm-free arch 文件），只做描述符算术，
   返回"是否需失效（`*flush`）"；arch 侧才碰 `MAIR/VTCR/VTTBR/dsb/tlbi`。全部可 host 测试。
   > **2026-12-02 修订（HV-046/通用）**：页池部分（与架构无关的位图分配）移到 `common/mm/pgpool.c`，
   > 改名 `pg_pool_*`，加已用计数，容量由 `CONFIG_PGTABLE_POOL_PAGES` 配置、默认 256 页；描述符算术
   > （`s2_map/unmap/protect`）仍在 `arch/arm64/mmu/`。见
   > [HV-046/通用 spec](../superpowers/specs/2026-12-02-hv046-common-pgpool-design.md)。
   > **2026-12-13 修订**：arm64 的池内存可由板级 `BOARD_S2_POOL_PA` 给出：一块 2 MB 对齐、任何 VM
   > 都不映射的 RAM，由 `el2_mmu_init` 恒等映射（与 ITS 表同样处理），不再占 EL2 镜像的 BSS。
   > qemu_virt 用 `0x7FE00000`（VM0 RAM 之下的最后 2 MB），镜像因此缩小 0.75–1 MB，为每 VM 状态的
   > 增长留出空间；启动时检查该块不与任何 VM 的 RAM 重叠（与 ITS 表同样）。RK3588 的池与 qemu_pc 的 NPT/EPT 池
   > 仍是镜像内静态数组，池满时再给它们预留块。
2. **初始映射用新 API 重建，并与旧静态值逐字节自检**：`stage2_init` 末尾比对 RAM 块、设备块、
   两处不映射的洞；不一致就打印 `[hv] stage2: EQUIV FAIL …` 并让该 VM 建表失败。这把
   "重构没改语义"变成可执行断言。
3. **属性**：Stage-2 描述符自带 `MemAttr`，`S2_ATTR_*` 是属性选择器而**不是 MAIR 槽号**；
   `MAIR_EL2` 保持 `el2_mmu.c` 的 slot0=Device / slot1=Normal（那是 EL2 自己 stage-1 的索引）。
4. **权限**：写保护走 S2AP（`S2_PROT_RO`），XN 是独立 flag；`attr` 字做全掩码校验，
   未知位与越界选择器一律 `S2_EINVAL`（否则会静默编码成别的属性）。
5. **fault 只停该 vCPU**：未处理的数据异常 → 打印 `[hv] s2 fault: vCPU<x> ipa=… fsc=… ec=…`
   → `vcpu_state_step(EV_OFF)` → `hv_restore()`。pCPU 继续调度其它 vCPU；该 vCPU 之后可被
   `CPU_ON` 复活（与 `CPU_OFF` 同一条边）。**数据异常路径不再有 `cpu_arch_halt()`**。
6. **TLB 保守全刷**：映射变更后 `tlbi vmalls12e1is` + `dsb ish`（VM 级）。

```mermaid
sequenceDiagram
    participant G as guest vCPU
    participant E as EL2 (handle_exit)
    participant M as mmio_handle_data_abort
    participant P as park_current_vcpu
    G->>E: EC=0x24 Data Abort
    E->>M: IPA 有 MMIO 处理器？
    alt 有
        M-->>E: 0（已模拟，ELR 前进）
        E-->>G: eret
    else 没有
        E->>E: data_abort_report()（vCPU 索引、IPA、FSC）
        E->>P: VCPU_EV_OFF
        P->>P: hv_restore()（回 run loop）
        Note over P: pCPU 继续 pick 其它 vCPU<br/>同核的其它 VM 不受影响
    end
```

## Considered Options

- **静态池 + 纯逻辑 API（选中）**——分配量可预算（64 页够 2 VM），编码可 host 测试，
  失败路径显式（`-ENOMEM` → 该 VM 不下发）。
- **动态 malloc 风格分配器**——否决：freestanding 没有堆，也不想为 stage-2 引入一个。
- **保留静态表、只加"改属性"补丁**——否决：加设备/改布局仍然要改常量，DM 之后没法用。
- **fault 时 halt pCPU**（现状）——否决：一个坏 guest 拖垮同核好 guest，与"多 VM 隔离"的目标冲突。
- **fault 时报给用户态 DM**——延后：`io_req` 环未落地（M13）。
- **改 `MAIR_EL2` 槽序来"统一"属性**——否决：stage-2 不读 MAIR，而 EL2 stage-1 在读；
  乱改会让 EL2 自己的 GIC/UART 映射变可缓存、镜像变 Device。测试专家交换槽位后，
  所跑 QEMU 场景仍通过；这只说明这些场景未检出该错误，不证明 QEMU 完全不建模属性。

## Consequences

- **属性验证缺口**：已有 host 描述符断言，但缺少 RO/XN 的 guest 负向访问门禁；
  不能由 MAIR 交换实验推导 XN 或权限无法在 QEMU 验证。真实 cacheability、共享性与
  设备访问行为仍待真机复验。
- **`s2_map` 无回滚**：中途 `ENOMEM` 会留下已装映射与已分配表页；当前唯一调用者失败即弃 VM，
  动态消费者（M13）必须自己 unmap。**2026-12-02 已解除（HV-046/ARM）**：`s2_map` 全有或全无，失败时撤销本次
  映射并回收它分配的表页。
- **`*flush` 暂无运行期消费点**：`stage2_init()` 确实调用 `stage2_flush_vm()`，但
  `VMALLS12E1IS` 针对当前 VMID，不是所有 VMID。建表时尚未安装目标 VTTBR；首次启动
  未复用 VMID 不能验证动态失效正确性。动态映射前须落实目标上下文、同步与失效测试。
- **保守全刷 TLB**：每次映射变更都 VM 级失效；升级条件 = 实测开销成为瓶颈（RK3588 直通）。
- **没有巨页拆分**：遇到"块中间改一页"的请求一律 `S2_EINVAL`；触发 = 第一个部分改写的
  消费者（MMIO 直通/按需调页）。**2026-12-02 已解除（HV-046/ARM）**：`s2_unmap` / `s2_protect` 先校验整段已映射，
  再在两端拆块（1 GB → 2 MB → 4 KB，翻译与属性不变），拆到一半表页耗尽返回 `S2_ENOMEM` 且翻译不变；`s2_map`
  仍不拆块。**TLBI 协议**：结构性修改只在目标 VM 没有 vCPU 在跑时进行（启动前，或 MEM_REGION 要求的
  paused + `EXEC_QUIESCED`），只要有描述符改动（含失败路径上的拆分与回滚），恢复前做一次整个 VMID 的
  `tlbi vmalls12e1is`。拆分后不合并回块。见
  [HV-046/ARM spec](../superpowers/specs/2026-12-02-hv046-arm-split-design.md)。
- **AMD 的同一协议（HV-046/AMD，2026-12-02）**：NPT 编辑（`svm/npt.c`，与 `s2_table.c` 逐函数同形）同样只在目标
  paused + `EXEC_QUIESCED` 时进行，有描述符改动（含失败路径上的拆分）就给目标每个已有 VMCB 的 vCPU 置
  `TLB_CONTROL`（有 FlushByAsid 为 3 = 只刷本 ASID，否则 1 = 全刷），在该 vCPU 下次 `VMRUN` 时生效；依赖 vCPU
  静态绑核（旧翻译只在它绑定的 pCPU 上）。还没 reset 过的 vCPU 没有 VMCB，reset / load 本来就置 1。
  写只读页或访问未映射 GPA 的 NPF 打印 GPA 与错误码后停该 vCPU（同 arm64 没有 MMIO 处理者的中止），转交 MMIO
  分发随指令解码归 HV-053。见 [HV-046/AMD spec](../superpowers/specs/2026-12-02-hv046-amd-npt-edit-design.md)。
- **`s2fault` 借用 `svm_xvm2` 拓扑**：两 VM 的 vCPU0 同 pCPU0，VM1 的输出才能证明 pCPU 没死；代价是它与
  xvm2 的 survivor 语义耦合。2026-12-03 更正（H-242）：VM1 一启动就打印的 banner 会早于 fault 出现，证明不了什么。
  现在 VM1 跑 `survivor` 用例，+300 ms 才打印；s2bounds、serror 也一样。
>
> **2026-11-29:** 动态映射协议落地（HSM-004a）：目标是 paused 且 `EXEC_QUIESCED`
> （ADR-0028），在 EL2 内临时把 `VTTBR_EL2` 换为目标 VMID 做 `tlbi vmalls12e1is`
> （IS 广播）后恢复；gate 用「map A → guest 读 A → unmap/map B → guest 读 B」
> 证明失效确实生效（第二次读必须看到 B）。仍不做运行中目标的并发映射。
>
> **2026-12-27:** TLBI 协议补两条。(1) 失败的 `s2_map` 一律要求失效：它可能挂上又还回过表页，走表缓存里会留下指向这页的项，之前第一个叶子就耗尽时漏了。
> (2) “没有 vCPU 在跑”不包括直通设备：SMMU 域会在设备 DMA 时改，所以表项用 store-release 写，新表页的内容先于指向它的表项可见。
> 拆块仍没有 break-before-make：输出地址不变，隔离不受影响，但设备自己对这一块的访问可能中止（已知缺口）。见 [spec](../superpowers/specs/2026-12-27-stage2-race-test.md)。
> 同日裁定不改代码：HSM ioctl 能在设备接着时撤掉 SMMU 块的一部分，但仓库里没有程序这样做。出现以下任一情况时重做，首选让 DM 拉起的 VM 的 SMMU 域一开始就按 4 KB 页映射：
> 对带直通设备的 VM 部分 UNMAP（balloon、按页回收、热迁移，或单独撤多个 memseg 中的一个）；域开始跟随 PROTECT；真机日志出现 `SMMUv3: event 0x20`。见[拆块 spec](../superpowers/specs/2026-12-28-stage2-live-split.md)。
