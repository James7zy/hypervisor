# DM-016b：ivshmem BAR2 真共享映射

**状态**：实现完成、自测通过，待关卡②（架构师）。分支 `feat/ivshmem-share`，基于 develop `130da87`。
**Linear**：H-284（DM-016b）。前置：H-171（DM-016，BAR2 陷入）。
**架构覆盖**：通用。hypervisor 的窗口检查、HSM、DM 都是 arch 无关代码；ARM（ECAM 总线）与 AMD（CF8/CFC 总线）两个 Linux gate 都验收。
**时间盒**：约 4 小时（12-04）。
**风险**：R3（Stage-2 与隔离约定：ADR-0038 规则 4 的修订）。按 REVIEW.md 做专项审查；真机验证缺口见文末。

## 现状（`grep` 核实）

- **hypervisor**：`mem_region_locked`（`hypercall.c`）对 post-launched 目标只允许 MAP 到 `[mem_base, mem_base + mem_size)`。PCI 窗口
  （ARM `0x1000_0000`–`0x3F00_0000`，AMD `0xC000_0000`–`0xFEC0_0000`）不在其中，回 EINVAL。代码在 common，两个 arch 都受影响。
- **HSM**：`memseg[vmid]` 每个 VM 一条记录，第二次 `SET_MEMSEG` 回 EBUSY；没有解除映射的 ioctl，页一直固定到 `VM_DESTROY`。
- **DM**：`ivshmem.c` 的 BAR2 每次访问都经 io_req 由 DM 服务（`ponytail:` 注释）。`vdev_baraddr` 只打日志。设备在 `launch_create`
  **之前**初始化，`pci_emul_alloc_bar` 一分配就打开解码，所以第一次 `vdev_baraddr` 时 VM 还是 EMPTY。
- **暂停**：`launch.c` 的 `pause_quiesced` 是 static。pCPU 上的 BLOCKED_IO vCPU 在 `sched.c` 里照常应答暂停（`pause_ack`），所以 DM
  在处理那个 vCPU 的配置写 io_req 时可以把 VM 暂停到静默。

## 决定

### D1 窗口怎么声明：新 hypercall `HC_VM_SET_MMIO_WINDOW`（0x0108）+ ioctl 30

| 方案 | 结论 |
|---|---|
| **新 hypercall + ioctl，写进 `launch_cfg`（选中）** | 与 HSM-003 的 `HC_VM_SET_AFFINITY` 同构：只对 CREATED 的 post-launched VM，写 create 时拿到的板级配置副本，下次 create 自动清掉。`a1` vmid、`a2` base、`a3` size，页对齐、不回绕，size 0 表示撤销 |
| `MEM_REGION` 的空闲 op 值 3 | 否决：MEM_REGION 是页表编辑，允许“已暂停的 STARTED”目标、带属性位；窗口是一次性的策略声明，生命周期规则不同，塞进去要在一个函数里分两套规则 |
| 板级 `vm_config` 静态字段 | 否决：VM2 的布局归 DM（ADR-0039），两边各写一份还要 host 测试保持相等；票面要求 DM 声明 |
| `SET_MEMSEG` 加 type（ACRN `ACRN_MEMMAP_MMIO`） | 否决：hypervisor 仍然要知道窗口；ACRN 的 type 区分的是来源（RAM / 主机 MMIO），不是目标范围 |

窗口只在 CREATED 时能改：guest 的设备树 / ACPI `_CRS` 在它整个生命里固定。来源检查（HV-039：每页用调用者自己的 Stage-2 翻译，
必须在 Service VM 已配置的 RAM 里）**不变**。窗口不检查是否与 RAM 窗口重叠：重叠只会多允许 RAM 窗口本来就允许的地址。

ABI 升到 **1.9**：`HC_VERSION_MINOR`、`HV_HSM_ABI_MINOR`、`tests/run_linux_xvm_test.py` 的 `ABI`（x86 gate 导入它）、
`tests/svm/expect/hcall.txt` 与 `tests/svm/cases/hcall.c`。

### D2 HSM：每个 VM 4 段，`UNSET_MEMSEG`（ioctl 29）

- `memseg[vmid][4]`，每段 `{gpa, pages, npages}`。`SET_MEMSEG` 拒绝与已有段的 GPA 重叠（EBUSY）。两个 arch 的页表本身也拒绝映射
  已映射的页（`s2_table.c`、`npt.c` 的 “already mapped”，EINVAL），但那是在 HSM 固定页之后；先在 HSM 拒绝，省一次固定与回滚，
  也让 UNSET 的“完全匹配”查找没有歧义。满 4 段也回 EBUSY。
- `UNSET_MEMSEG` 只接受与某段**完全相同**的 `(user_vm_pa, len)`，`vma_base`/`attr` 必须为 0。先 `MEM_REGION UNMAP`，**成功后**才解除固定；
  hypervisor 拒绝（VM 在跑：EBUSY）时什么都不变。
- `VM_DESTROY` 成功后释放该 VM 的所有段；卸载时同样逐段。
- 共享内存是 tmpfs 页：`pin_user_pages_fast(FOLL_WRITE | FOLL_LONGTERM)` 对 shmem 可用（不需要回写跟踪）。

### D3 DM：设备在 VM 存在后映射，BAR 移动时暂停 → 解除 → 映射 → 恢复

- `ivshmem` 记两个地址：`want`（guest 让 BAR2 解码在哪，0 表示没有）与 `at`（VM 里实际映射在哪）。`bar2_sync` 让 `at` 追上 `want`。
- **VM 出现之前**（EMPTY）只记录。`launch_create` 在 `vm_setup_memory` 之后调用 `pci_vm_created`：PCI 核心声明自己的窗口
  `[membase, memlimit)`，再通知每个设备（新可选回调 `vdev_vm_created`）；ivshmem 此时映射，不需暂停（VM 尚未运行）。
- **VM 运行中**，只有 guest 的配置写会触发 `vdev_baraddr`：`vm_pause_quiesced`（从 `launch.c` 移到 `vmmapi.c`）→ `vm_unmap_memseg`
  旧地址 → `vm_map_memseg_vma` 新地址 → `vm_resume`。暂停失败或映射失败都恢复 VM、打一行错误，BAR2 留在未映射状态：
  guest 的访问回到 DM，读全 1、写丢弃，并计入 `trapped`。
- 陷入的数据路径删除。BAR0 的寄存器照旧陷入。停止时的统计行改为 `dm: vmN ivshmem maps M unmaps U trapped T`。

```mermaid
sequenceDiagram
    participant G as VM2 guest
    participant HV as hypervisor
    participant HSM as HSM
    participant DM as DM（pci_core + ivshmem）
    Note over DM: 设备初始化：BAR2 解码，want=地址，VM 为 EMPTY，只记录
    DM->>HSM: VM_CREATE, SET_MEMSEG(RAM)
    DM->>HSM: VM_SET_MMIO_WINDOW(PCI 窗口)
    HSM->>HV: HC_VM_SET_MMIO_WINDOW（仅 CREATED）
    DM->>HSM: SET_MEMSEG(BAR2, shm vma)
    HSM->>HV: MEM_REGION MAP（目标在 RAM 窗口或 PCI 窗口内）
    DM->>HSM: VM_START
    G->>HV: 写 BAR2 寄存器（ECAM / CF8）
    HV->>DM: io_req（vCPU BLOCKED_IO）
    DM->>HSM: VM_PAUSE，等 QUIESCED
    DM->>HSM: UNSET_MEMSEG(旧地址)
    HSM->>HV: MEM_REGION UNMAP，成功后才解除固定
    DM->>HSM: SET_MEMSEG(新地址)
    DM->>HSM: VM_RESUME
    DM->>HV: io_req 完成
    G->>G: 访问 BAR2：直接命中共享页，无 io_req
```

```mermaid
classDiagram
    class pci_vdev_ops {
        vdev_baraddr(ctx, d, idx, enabled, addr)
        vdev_vm_created(ctx, d)  新
    }
    class ivshmem {
        mem / size
        want / at / live
        maps / unmaps / trapped
        bar2_sync(running)
    }
    class pci_core {
        init_pci(membase, memlimit)
        pci_vm_created(ctx)  新
    }
    class vmmapi {
        vm_pause_quiesced / vm_resume
        vm_map_memseg_vma / vm_unmap_memseg
        vm_set_mmio_window
    }
    class HSM {
        memseg[vm][4]
        SET_MEMSEG / UNSET_MEMSEG
        VM_SET_MMIO_WINDOW
    }
    class hypervisor {
        launch_cfg.mmio_base/size
        mem_region_locked: in_window(RAM) or in_window(MMIO)
    }
    pci_vdev_ops <|.. ivshmem
    pci_core --> pci_vdev_ops : 调用
    ivshmem --> vmmapi
    pci_core --> vmmapi
    vmmapi --> HSM : ioctl
    HSM --> hypervisor : hypercall
```

## 设计模式检查（GoF）

- **选用：Observer（经已有的函数指针表）**。“VM 已创建”是 `launch_create` 发出的事件，设备在 `pci_vdev_ops` 里多一个可选回调接收；
  与 `vdev_baraddr` 同一张表、同一种形态。
- **复用：HSM-003 的“板级配置副本”**（`launch_cfg`，接近 Prototype：create 时拷贝原型，运行期只改副本）。窗口与亲和同存同清。
- **放弃：在 `pci_vm_created` 里重放 `vdev_baraddr(on)`**（不加新回调）。virtio-pci 的 `bar_moved` 不幂等，重放会把门铃 ioeventfd
  再登记一次。
- **放弃：Command / 撤销日志**管理 HSM 段：4 条定长记录加“完全匹配才解除”足够。
- **放弃：Strategy**区分“陷入 / 映射”两种 BAR2：陷入路径删掉了，只剩失败时的计数。

## 与 ACRN 的差异

| 点 | ACRN | 本仓库 |
|---|---|---|
| MAP 目标范围 | 只受 EPT 地址宽度限制（`ept_is_valid_mr`） | RAM 窗口或 DM 声明的 PCI 窗口（更严） |
| UNSET_MEMSEG | 只拆 EPT，页一直固定到 VM 销毁 | 拆成功后立即解除固定 |
| dm-land ivshmem | init 时按 BAR 初值映射一次；guest 重编程 BAR2 后失效（源码 TODO） | 跟随解码开关与移动 |
| 运行中改 EPT | 直接改，靠 vCPU 请求刷 TLB | 必须先暂停并静默（ADR-0038 规则 4） |
| 窗口声明 | 无 | `HC_VM_SET_MMIO_WINDOW` |

## 验收与证据

- **host**：`hypercall_test`（窗口的权限、生命周期、对齐、窗口内外、边界、create 清除）；`ivshmem_test`（create 时声明并映射、
  关解码 / 移动 / 恢复的调用序列、映射失败与暂停失败、映射的就是共享对象）；`vmmapi_test`（三个新 ioctl 的编码）。
- **ARM Linux gate**：
  - `hsm_test 0 memseg 2 …`：声明前 EINVAL、窗口内 0、重叠 EBUSY、跨窗口末端 EINVAL、GIC 与 ECAM EINVAL、错误的 unmap EINVAL、
    第 5 段 EBUSY、静态 VM1 EPERM；
  - 64 次 BAR2 读使 `hsm-upcall` 计数增长 < 16，64 次 BAR0（陷入）读增长 ≥ 48；
  - 原有的 HYPERSHM / LIVE / 回写检查照旧通过；
  - guest 直接写 BAR2 寄存器把它挪到 `0x2000_0000`：旧地址读全 1（DM 记一次 miss），新地址读到 HYPE，并且写入能被 Service VM 读到，
    之后挪回；
  - DM 停止行 `ivshmem maps M unmaps M-1 trapped 0`。
- **AMD Linux gate**：同样的 memseg 序列（窗口 `0xC000_0000`+`0x3EC0_0000`）、upcall 对照、BAR 挪走后 sysfs 旧映射读全 1，
  DM 停止行 `trapped 0`、`unhandled 1`。
- **变异**：每个新检查至少一个变异让 gate 失败，记录在切片报告里。

## 已知缺口

- **真机缓存一致性（R3 记录）**：arm64 上 sysfs `resourceN` 的 mmap 用 `pgprot_device`，Stage-2 是 Normal WB，组合结果是 Device；
  Service VM 一侧是可缓存映射。真机上属性不一致、不保证一致性，QEMU TCG 没有缓存所以看不出。真机上 guest 要用可缓存映射
  （`memremap` 等）访问 BAR2，或 hypervisor 对这类段强制属性；归后续真机票。
- 映射固定为 RWX、写回（SET_MEMSEG 的 `attr` 仍须为 0）：共享内存在 VM2 里可执行。ACRN 的 `prot` 参数没有引入。
- 每个 DM 进程只服务一次 create：`at` 不随 destroy 清零（`ponytail:` 注释）。
- 每次移动暂停两次（先出后进）；Linux 启动时约 8 次解码变化，gate 中未见可感知的延迟。
- 每 VM 4 段。
- DM 死掉后映射保留到 VM 销毁（与 RAM 相同，ADR-0038 规则 5）。
