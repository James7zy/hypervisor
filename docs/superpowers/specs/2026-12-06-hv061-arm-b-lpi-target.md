# MSI 直通/ARM-b：物理 LPI 跟随 guest 的 vITS collection

**状态**：实现完成。结果见文末。
**时间盒**：6 小时（2026-12-05 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**设计依据**：[ADR-0044](../../adr/0044-msi-passthrough.md)（做法 A：hypervisor 的消息、物理 ITT 只有 hypervisor 的事件）；
[/ARM spec](2026-12-05-hv061-arm-design.md) D3 留下的 `shortcut:`（LPI 目标固定为 vCPU0 的 pCPU）。
**架构覆盖**：ARM（`irq/gic_its*.c`、`vgic/vgic_its.c`、`guest/vm.c`）+ 通用 `common/irq/ptdev.c` 一个新函数（x86 不调用它，行为不变）。
**ABI**：不变。
**风险**：R3（中断路由：hypervisor 在 guest 的命令驱动下改写物理 ITS）。

## 目标

- 绑定时物理目标 = vITS 此刻把 (DeviceID, EventID) 翻译到的那个 vCPU 所在的 pCPU；翻译不出时取 vCPU0。
- guest 改变一个已绑定事件的目标（`MOVI`、`MAPC` 重映射它的 collection、`MAPTI` / `MAPI` 重建它）后，hypervisor 发物理 `MOVI` + `SYNC`。
  物理命令不在中断上下文发；守住已有的锁与命令等待（卡住即停机）；与解绑、并发重绑的顺序说清楚。
- 验收：host 测试（vITS 命令 → 物理 MOVI、与解绑和竞争的顺序）；Linux gate 里 VM2 把 edu 的 MSI 亲和性挪到 vCPU1 后，中断照样到达，
  而且物理上落在 vCPU1 的 pCPU（hypervisor 的 trace 证明）；去掉物理 MOVI 的变异让这条证据失败。

不做：guest CPU 下线时的整体迁移（`MOVALL`，Linux 无 GICv4 时不发）；GICv4 直接注入；x86 的“物理目标随 guest 亲和性移动”
（ADR-0044 已知限制的 x86 半句，与本票无关）。

## 现状（改前，读代码核实）

- `vm_arch_msi_bind`（`guest/vm.c`）一律 `gic_its_map(bdf, idx, k, vcpu_pcpu[0])`。LPI 在 vCPU0 的 pCPU 上到达，`vits_inject_msi`
  翻译到 guest collection 指的 vCPU，不是本 pCPU 的就 `vgic_inject_spi` 跨 pCPU kick：每个中断多一次 IPI 的延迟。
- **vITS 根本不做 `MOVI`**：`its_cmd` 的 `default` 分支把它记成 `cmd_err` 跳过。Linux 写 `smp_affinity` 时 `its_set_affinity`
  只发 `MOVI`，所以今天 guest 改亲和性连虚拟层面都不生效——中断仍按旧 ITE 的 collection 投递。
- `gic_its_map` 对已在用的槽什么也不发。
- Linux 的 `its_send_movi`（`irq-gic-v3-its.c`）在 `MOVI` 之后 `SYNC` 到**原来的** collection（`its_build_movi_cmd` 返回
  `dev_event_to_col`，此时 `col_map` 还没改）。

## 决定

### D1 绑定时问 vITS：`vits_msi_vcpu`

`vgic_its.c` 新增 `u32 vits_msi_vcpu(m, devid, event)`：在 `its->lock` 下走与 `vits_inject_msi` 相同的 DTE → ITE → CTE（抽出
`coll_vcpu`、`ite_vcpu` 两个小函数，注入与查询共用），返回 vCPU 号，翻译不出返回 0。不要求 ITS 已使能、重分发器已开 `EnableLPIs`：
目标只跟 collection，注入时那两项照旧再查（否则 guest 先绑定后开 LPI 时，目标会永远停在 vCPU0）。

`vm_arch_msi_bind` 改为 `gic_its_map(bdf, idx, k, vcpu_pcpu[vits_msi_vcpu(m, bdf, data)])`——DeviceID 是 BDF，EventID 是 guest 写的
`data`，与投递时的翻译键相同。Linux 的 MSI 是先激活（vITS `MAPTI`）再写消息，所以绑定时通常已经能翻译到 guest 选的 CPU。

### D2 vITS 改了目标之后：`ptdev_msi_retarget`，在 vITS 锁外

- vITS 补上 `MOVI`（照 KVM `vgic_its_cmd_handle_movi`）：ITE 有效、旧 collection 与新 collection 都映射到本 VM 的 vCPU，否则跳过计数；
  改写 ITE 的 ICID，LPI 若在旧 vCPU 上待投递就挪到新 vCPU（`lpi_move`，两个 vCPU 各自的 `spi_lock`）并 refill。已在 LR 里的
  不动，等同已经投递。Xen 在这里留了 TODO 不挪；不挪的后果是 guest 下线那个 CPU 时（Linux 先 `MOVI` 走再 `CPU_OFF`），待投递位
  留在下线 vCPU 上，`vgic_init` 清掉，边沿中断丢失。
- `MOVI`、`MAPC`、`MAPTI` / `MAPI` 成功时置 `moved`。`vits_mmio` 在**释放 `its->lock` 之后**调通用层的 `ptdev_msi_retarget(m)`。
- `ptdev_msi_retarget`（`ptdev.c`）在 `ptdev_lock` 下对本 VM 每个活着的槽用它记着的消息再调一次 `vm_arch_msi_bind`——就是 guest
  改写消息时已有的“重绑同一槽”路径，arm64 的实现重新问 D1 的目标。**没有新 arch 钩子**；x86 从不调它。
- `gic_its_map` 对在用的槽：新 pCPU 的重分发器可用且与记录的不同 → `its_move_cmds` = `MOVI(dev, ev, 新 ICID)` + `SYNC(旧 RDbase)`，
  更新记录；新 pCPU 不收 LPI 就留在原处（vITS 照旧 kick）。**在用的槽永不拒绝**，所以重绑失败不会把绑定丢掉。
- `DISCARD`、`MAPD V = 0` 不触发：翻译不出的 LPI 在注入时本来就丢，物理目标停在哪里无所谓；之后的 `MAPTI` 会触发。

### D3 锁顺序与上下文

```
vdev_lock → ptdev_lock → vITS its->lock → { s2_op_lock、本 pCPU 的 RAM 窗口、vCPU spi_lock } ；物理 its_lock 是叶子
```

- 新增的边只有 `ptdev_lock → its->lock`（绑定时 `vits_msi_vcpu`）。反方向从不出现：`vits_mmio` 先放 `its->lock` 再进 `ptdev_lock`；
  `vits_inject_msi` 持 `its->lock` 时不碰 ptdev。若在 vITS 命令处理里（持 `its->lock`）直接发物理 `MOVI`，就要在持 `its->lock` 时拿
  `ptdev_lock` 找槽，与绑定路径成 ABBA——这是放弃“就地 MOVI”的原因。
- 物理命令只从陷入上下文发：配置空间写（`pci_vdev` → `ptdev_msi_set`）与 vITS 帧的 MMIO 写（`vits_mmio` → `ptdev_msi_retarget`），
  EL2 中断屏蔽。中断处理（`ptdev_msi_irq`）只读绑定、不发命令，不变。`its_send` 的有界等待与卡住停机不变。
- 绑定时读 guest 表走 `its_mem`：本 pCPU 的 RAM 窗口在陷入里一次映射一次解除，忙则拒绝 → 目标取 vCPU0（不丢绑定，只是可能多一次 kick，
  下一次触发重定向时修正）。

### D4 竞争

- **重定向与解绑**：都在 `ptdev_lock` 下。解绑在前，重定向看不到那个槽，不会对已 `DISCARD` 的事件发 `MOVI`；重定向在前，解绑的
  `DISCARD` / `SYNC` 用槽里更新后的 pCPU 的 RDbase。`slot[]` 照旧只在 `ptdev_lock` 下改。
- **两个 vCPU 并发发 vITS 命令**：各自在 `its->lock` 下改表、释放、再各自 `ptdev_msi_retarget`。每次重定向都在 `its->lock` 下读**当前**
  的表，最后一次重定向发生在最后一次改表之后，所以物理目标收敛到最终的表，中间状态最多多发一次 `MOVI`。
- **重定向与 guest 重写消息**（`ptdev_msi_set`）：同在 `ptdev_lock` 下串行，二者都调同一个 bind，结果相同。
- **`MOVI` 时 LPI 正在路上**：在旧 pCPU 上到达的那一个由 `vits_inject_msi` 按新表翻译到新 vCPU（kick 一次），与硬件“亲和性改得太晚，
  刚发出的中断还在旧 CPU”相同；物理 ITS 的 `MOVI` 自己负责搬待处理状态（IHI0069 5.3.17），`SYNC` 旧 RDbase 后才算完。
- **VM 复位 / 销毁**：`ptdev_reset_vm` / `ptdev_release_vm` 在 `ptdev_lock` 下清掉全部 MSI 绑定，此后的重定向找不到槽。

## 时序

```mermaid
sequenceDiagram
    participant G as VM2 Linux（vCPU0 / vCPU1）
    participant V as vgic_its.c
    participant P as ptdev.c
    participant VM as guest/vm.c
    participant I as irq/gic_its.c
    participant H as 物理 ITS
    participant E as el2_irq_handler（vCPU1 的 pCPU）

    G->>V: echo 2 > smp_affinity → MOVI(dev, ev, ICID1)（CWRITER 陷入）
    V->>V: its->lock：ITE.ICID = 1，待投递位随之挪，moved
    V->>V: 释放 its->lock
    V->>P: ptdev_msi_retarget(VM2)
    P->>P: ptdev_lock：VM2 的每个槽
    P->>VM: vm_arch_msi_bind(同一槽、同一消息)
    VM->>V: vits_msi_vcpu(bdf, data) = 1（its->lock）
    VM->>I: gic_its_map(..., vcpu_pcpu[1])
    I->>H: MOVI(dev, idx, ICID = pCPU2) + SYNC(pCPU3 的 RDbase)
    Note over G,H: edu 再发 MSI
    H->>E: LPI 8192 + k 到 pCPU2
    E->>P: ptdev_msi_irq(k) → vits_inject_msi
    P-->>G: vCPU1 是本 pCPU 的当前 vCPU：本地 vgic_flush，不 kick
```

## 结构

```mermaid
classDiagram
    class vgic_its_c {
        its_cmd() MOVI / MAPC / MAPTI 置 moved
        lpi_move()
        coll_vcpu() ite_vcpu()
        vits_inject_msi()
        vits_msi_vcpu()
    }
    class ptdev_c {
        msi[PTDEV_MSI_MAX]
        ptdev_msi_set()
        ptdev_msi_retarget()
    }
    class vm_c_arm64 {
        vm_arch_msi_bind()
    }
    class gic_its_c {
        slot[k].cpu
        gic_its_map() 在用的槽 → MOVI
    }
    class gic_its_tbl_c {
        its_movi()
        its_move_cmds()
    }
    vgic_its_c --> ptdev_c : 锁外 ptdev_msi_retarget
    ptdev_c --> vm_c_arm64 : vm_arch_msi_bind（ADR-0015 钩子，已有）
    vm_c_arm64 --> vgic_its_c : vits_msi_vcpu
    vm_c_arm64 --> gic_its_c : 槽、DeviceID、EventID、pCPU
    gic_its_c --> gic_its_tbl_c : 编码
```

## 设计模式检查（GoF）

- **复用 Bridge**（ADR-0015 的 `vm_arch_msi_bind`）：重定向就是“同一槽、同一消息再绑定一次”，与 guest 改写消息走同一个实现；
  不加 `vm_arch_msi_retarget` 新钩子。
- **复用 Command**：ITS 命令本身是命令对象；`its_move_cmds` 与 `its_bind_cmds` 同形，只组一批。
- **复用 Adapter 的分工**：`guest/vm.c` 把“guest 翻译到的 vCPU”适配成“pCPU 的 collection”，`gic_its.c` 仍不认识 VM（current-architecture
  的“物理 GIC 与 vGIC 分开”）。
- **放弃 Observer**（vITS 维护订阅者列表、按事件通知）：只有一个接收方（ptdev），一个直接调用足够；按 (DeviceID, EventID) 过滤要 vITS
  知道哪些事件被直通，而遍历 64 个槽很便宜。
- **放弃 Mediator / 反向表**（Xen 的“主机 LPI → (VM, vLPI)”表随 vITS 命令维护）：ADR-0044 已因同样理由放弃做法 B。
- **放弃“到达时发现远端再补 MOVI”**（惰性重定向）：要么在中断上下文发物理命令（不允许），要么加每 pCPU 的延迟工作队列，都比在命令陷入里
  同步做更重。

## 与参照的差异

| 参照 | 做法 | 这里 |
|---|---|---|
| Xen `vgic-v3-its.c` / `gic-v3-its.c` | 主机 LPI 一律 `MAPTI` 到 collection 0；vITS 的 `MOVI` 只改 `pending_irq.lpi_vcpu_id`，物理不动，待投递不挪（TODO） | 物理 LPI 跟随 guest 的 collection；待投递位随 `MOVI` 挪 |
| KVM `vgic-its.c`（无 GICv4） | `MOVI` 改 `irq->target_vcpu`，待投递随 ap_list 迁移；宿主中断亲和性由宿主（irqbalance）管，与 guest 无关 | 同样搬待投递；hypervisor 自己就是宿主，直接 `MOVI` 物理 ITS |
| KVM + GICv4 | `its_map_vlpi` 随 vPE 迁移 | 没有 GICv4 |
| ACRN x86 `ptirq_build_physical_msi` | guest 每次写 MSI 地址（目标）时按 vCPU 的 pCPU 算物理目标，重写 IRTE | 同一思路；arm64 的目标不在消息里而在 guest 的 ITS 表里，所以由 vITS 命令触发 |
| Linux `its_send_movi` | `MOVI` 后 `SYNC` 原 collection | 相同（`its_move_cmds`） |

## C 编码规范（ACRN 指南）的例外

- **C-CU-02**（单出口）：`gic_its_map` 仍有提前返回（沿用 /ARM spec 已记的例外）；`its_cmd` 的 `switch` 各分支 `return`，与已有分支一致。
  新函数 `coll_vcpu`、`ite_vcpu`、`lpi_move`、`vits_msi_vcpu`、`its_movi`、`its_move_cmds`、`ptdev_msi_retarget` 单出口。
- 其余按指南：无递归、无 VLA、显式无符号常量；`(u32)(e & ~VALID)` 的截取由前面的范围检查限定（C-TY-13，同 /ARM spec）。

## 测试

- host（`make host-test`）：
  - `gic_its_test`：`MOVI` 的 DeviceID / EventID / ICID 字段按 QEMU 的提取读回；`its_move_cmds` = `MOVI` 新 ICID + `SYNC` 旧 RDbase。
  - `vits_test`：`MOVI` 改写 ITE 的 ICID、待投递位从旧 vCPU 挪到新 vCPU（不待投递时不凭空出现）、之后注入到新 vCPU；未映射的事件、未映射的
    新 / 旧 collection 被跳过、ITE 不变、不触发重定向；`MAPC`、`MAPTI` 触发，`INV`、`INVALL`、`SYNC`、`DISCARD` 不触发；桩
    `ptdev_msi_retarget` 断言被调用时 `its->lock` 已释放，并在其中调 `vits_msi_vcpu` 看到的是新 vCPU（锁顺序与“改表先于重定向”）；
    `vits_msi_vcpu` 对未映射设备 / 事件、越界 DeviceID 返回 0。
  - `ptdev_test`：`ptdev_msi_retarget` 只对该 VM 的活槽、用最新消息、原槽号重绑；刚被清掉的槽不重绑（与解绑的顺序）；别的 VM 不动；
    bind 拒绝时绑定保持（不解绑、仍能投递）。
- Linux gate（`make test-linux`，钉住的镜像，不换 initramfs）：VM2 的 edu MSI 那一步之后，VM0 先排空 pCPU2、3 的 trace 缓冲，再在后台
  收集；VM2 `echo 1 > /proc/irq/N/smp_affinity`，经 `resource_peek` 写 edu 的 `0x60` 寄存器三次（各发一个 MSI），再 `echo 2` 后三次；
  停止收集，统计两个 pCPU 的 trace 里 `TRACE_VMEXIT_EXTERNAL_INTERRUPT` 且 INTID ≥ 8192 的记录。判据：guest 的 `/proc/interrupts`
  该行 CPU0、CPU1 各 +3；物理 LPI 在 pCPU3（vCPU0）与 pCPU2（vCPU1）各 3 次、同一个 INTID。没有物理 `MOVI` 时 6 次会落在同一个 pCPU。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | rc 0；`gic_its` 49 项、`vits` 149 项、`ptdev` 115 项 |
| `make`、`make dm`、`make -s dm-x86` | rc 0 |
| `make test` | rc 0（唯一的 `service reported quiescence FAIL` 行是已知的预期行）；smmu 场景 `GIC ITS ... on`、`vITS present` 照旧 |
| `make test-linux`（钉住的镜像） | rc 0：`HV-061/ARM-b: VM2 moved edu's MSI (IRQ 15) to vCPU0, then vCPU1: guest CPU0/CPU1 +3/+3; physical LPI 8192 on pCPU3 x3, pCPU2 x3` |
| x86：`test-x86`、`test-x86-linux`、`test-x86-dm`，SVM 与 VMX | 全部 rc 0（`test-x86` 两种各 11 个场景 PASS）；通用层只加了 x86 不调用的 `ptdev_msi_retarget` |

变异（各做一次，确认失败后还原）：

- gate：`gic_its_map` 对在用的槽不发 `MOVI`：`test-linux` 失败，`AssertionError: {2: {}, 3: {8192: 6}}`——六个 LPI 全在 vCPU0 的 pCPU3。
- host 12 处：`its_move_cmds` 的 `SYNC` 发给新 ICID、`its_movi` 不截 ICID、`MOVI` 不挪待投递位、`MOVI` / `MAPC` / `MAPTI` 不置 `moved`、
  重定向挪进 vITS 锁内、`MOVI` 不查新 / 旧 collection、`MOVI` 不改 ICID、`vits_msi_vcpu` 失败时回 vCPU1、`ptdev_msi_retarget` 不按 VM
  过滤：对应的 `gic_its_test` / `vits_test` / `ptdev_test` 全部失败。

第一次 `test-linux` 即通过：Linux 对这个 MSI 初始选的是 CPU0（绑定时 vITS 已翻译到 vCPU0），`echo 1` 不发 `MOVI`，`echo 2` 发一次。

## 已知缺口

- `MAPC` 把一个在用的 collection 改到别的 vCPU 时，已待投递的 LPI 不随之挪（Linux 不重映射在用的 collection）。
- 物理目标只跟 guest 的 collection；VM 的 vCPU 本身不迁移（静态亲和，sched.c B1 不变量），所以不需要随 vCPU 迁移再 `MOVI`。
- 每次 `MOVI` / `MAPC` / `MAPTI` 后遍历 64 个槽、每个本 VM 的槽读三次 guest 表；guest 频繁改亲和性时这是命令陷入里的固定开销。
- QEMU 上 ITS 的 `MOVI` 搬待处理状态与 `SYNC` 完成语义只按 TCG 模型验证；RK3588 的 GIC-600 ITS 需在真机核对。
