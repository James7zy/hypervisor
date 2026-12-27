# 公共 ABI v1 冻结：版本号与兼容规则

> **Status:** Accepted（架构师，2026-12-01）。**归属:** XL-005（[H-158](https://linear.app/jamestam/issue/H-158)），
> 批次 HSM-Core。**前提:** [[0022-hypercall-abi-vendor-range-table-dispatch]]、[[0034-arch-neutral-hypercall-abi]]。
> 修订 0022 的“0.x minor 不承诺兼容”。

hypervisor、HSM 与用户态 DM 之间有三块共享契约：hypercall（调用号、参数、返回字、错误码）、io_req 共享页
布局、HSM 的 ioctl 接口。0.x 期间每个切片都可能改它们（ADR-0022 只承诺“号码只增不改”）。XL-010 已把架构
语义从这三块里拿掉；DM-Core 即将开工，DM 代码一旦写起来，契约再变就要三层一起返工。所以要在 DM 开工前
把版本号和兼容规则定下来。

**Decision:** hypercall `HC_VERSION` 返回 **1.0**（`major << 16 | minor`），三块契约共用这一个版本号。
同一 major 内，已发布的东西不改、不删、不复用，只能追加，追加时 minor 加一。HSM 在加载时查 major，
不是 1 就拒绝加载；它向用户态报告的 minor 取 hypervisor 与自己两者中较小的那个。

```mermaid
sequenceDiagram
    participant D as DM（用户态）
    participant M as HSM（Service VM 内核）
    participant H as hypervisor
    M->>H: HC_VERSION
    H-->>M: 1.0
    alt major != HV_HSM_ABI_MAJOR
        M-->>M: 拒绝加载（-EPROTONOSUPPORT）
    else major 相同
        D->>M: HV_HSM_IOCTL_VERSION
        M-->>D: 1.min(hv minor, HSM minor)（DM 按它判断可用的调用）
    end
```

## v1 冻结的内容

| 契约 | 冻结的内容 | 来源 |
|---|---|---|
| hypercall 号 | `HC_NR(module, index)`：`0x0000` VERSION、`0x0100..0102` VM_QUERY/PAUSE/RESUME、`0x0200..0201` IO_REQ_PAGE/DONE、`0x0300..0301` MEM_REGION/GPA2HPA、`0x0401` IRQ_OWNER_QUERY、`0x0402` VM_IRQLINE、`0x0404..0405` PTDEV_ASSIGN/RELEASE | `hypervisor/include/hypercall.h` |
| 保留号 | `0x0400`（已退役，永不复用）、`0x0403`（INJECT_MSI，形状已定、未实现） | 同上 |
| 参数与返回 | 各调用的参数位置、位域（如 MEM_REGION 的 `op|R|W|X|memtype`）、返回字编码；返回字只能追加新位 | ADR-0022、0034 |
| 错误码 | `0` / `-1` EINVAL / `-2` EPERM / `-3` ENOSYS / `-4` ENODEV / `-5` EBUSY；只能追加 | `hypercall.h` |
| io_req 页 | ACRN `acrn_io_request` 布局：每槽 256 字节、槽号即 vCPU 号、16 槽一页；`type` MMIO=1；`mmio` 的 direction/address/size/value 在偏移 64/72/80/88，方向 READ=0/WRITE=1；状态 PENDING=0/COMPLETE=1/PROCESSING=2/FREE=3；`processed` 在偏移 136 | `io_req.h` 的 `_Static_assert` |
| upcall | Service VM 设备树里 `compatible = "hyper,hsm"` 节点的第一个中断：有新请求时 hypervisor 拉它（脉冲） | HSM-007/ARM |
| HSM ioctl | magic `'H'`；契约内的编号 0（VERSION）、1–3、5（STOP）、7、8、10–16；各结构体布局只用 `unsigned int` / `unsigned long long` 与显式填充，只支持 64 位用户态（没有 compat_ioctl） | `guest/hsm/hsm_uapi.h` |
| 测试专用（不属于契约，号码保留） | ioctl 4（内核模式 START）、6（IO_PROBE）、9（MEM_CHECK）；`HV_HSM_IO_TEST_IPA`、`*_MAGIC`、`HV_HSM_MEM_IPA`；hypercall `0x0001` | 以后可改可删，不算 major 变更。2026-12-26 补：IO_PROBE 与 MEM_CHECK 在 Service VM 里回 `EPERM`，MEM_CHECK 只读 `HV_HSM_MEM_IPA`（[HSM 随机测试](../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)） |

各架构把调用号放到线上的方式（arm64 为 `0x87000000 | nr`，见 ADR-0034）**不属于 v1 契约**，由 arch 自己定，
可以单独迁移。已知 arm64 的 `0x87` 不合规：它的 owner 号是 7（不属于 hypervisor，SMCCC 新版把它分给厂商 EL3 monitor），厂商 hypervisor 段是 6（`0x86000000`），
ADR-0022 称其为“vendor 段”是错的。迁移是安全的：旧 HSM 的 VERSION 调用会得到 NOT_SUPPORTED，于是拒绝加载，
不会静默错号。迁移连同 PSCI_FEATURES 不报告调用约定版本查询（Linux 因此认为没有 1.1 调用通道）一起记为
arm64 的调用约定合规缺口（HV-005/ARM-b，[H-244](https://linear.app/jamestam/issue/H-244)），在 RK3588 或任何与其他
hypervisor 服务共存的场景之前处理。**已于 2026-12-03 处理**（线上值 `0x86000000 | nr`、Call UID、PSCI_FEATURES 报告
SMCCC_VERSION，见 [ADR-0022 的 H-244 修订](0022-hypercall-abi-vendor-range-table-dispatch.md)）；v1 契约不变。

## 兼容规则

1. **minor 追加**：新调用、新 ioctl、返回字新位、新错误码、结构体尾部新字段（同时加大 ioctl 的 size）
   都只加 minor。DM 用 HSM 报告的 `minor >= N` 判断能否使用某个新调用——HSM 报告的是自己也支持的 minor，
   所以旧 HSM 跑在新 hypervisor 上时 DM 不会去调 HSM 没有的 ioctl；hypervisor 对不认识的调用号返回 ENOSYS。
2. **major 变更**：改号、改参数含义、删除调用、改 io_req 布局、改已有结构体，都是 major 变更，
   必须写新 ADR。HSM 按 major 拒绝加载，不做跨 major 兼容。
   > 2026-12-26 补：`SETUP_VM_EVENT_FD` 的登记现在也随 VM 的 DESTROY 结束，并通知持有者一次（`hsm_uapi.h`）。没有新调用号、新返回位或新错误码，`fd = -1` 的 EINVAL / EPERM 本来就有，所以不加 minor。旧 HSM 从不结束登记，新 DM 在它上面读到 0，把 VM 当成自己的，和以前一样（[VM 被别的进程销毁之后](../superpowers/specs/2026-12-26-vm-event-after-destroy.md)）。
3. **公共契约不出现架构术语**：hypercall 头、HSM uapi 头与本 ADR 不用任何中断控制器或调用约定特有的
   词（清单即 `check-arch-boundary.sh` 的 gic-terms 规则）。通用代码由该脚本守住；uapi 头的注释靠评审守住。

> **2026-12-02 修订（DM-012/AMD，[H-267](https://linear.app/jamestam/issue/H-267)）：ABI 1.3，端口 I/O 请求。**
> 判断依据是规则 1，不是规则 2 的“改 io_req 布局”：
>
> - io_req 新出现的类型值 `ACRN_IOREQ_TYPE_PORTIO`（0）本来就在 v1 号段里保留着；
> - `acrn_pio_request` 的 address、size、value 与 MMIO 请求同偏移，页、槽、状态字都不变；
> - HSM uapi 的 `hv_hsm_io_req` 在尾部追加 `type`、`reserved`（32 → 40 字节），WAIT、COMPLETE 的 size 跟着变大。
>
> 旧的 32 字节 ioctl 号继续服务。两个方向的兼容：
>
> - **旧 DM、新 HSM**：1.2 的 DM 收到端口请求时，会把它当作 64 KB 以下的 MMIO 地址处理，那里没有映射，结果是空总线。所以 x86 DM 要求 HSM minor ≥ 3 才拉起 VM。
> - **新 DM、旧 HSM**：HSM 报告 minor < 3 时，DM 改用 32 字节调用，并把请求的 type 置为 MMIO。
> hypervisor 只给 DM 拉起的 x86 VM 发端口请求，arm64 不发。
> 三处版本期望（host、SVM hcall 场景、两个 Linux gate）一起改到 1.3。
> 细节见 [DM-012/AMD spec](../superpowers/specs/2026-12-02-dm012amd-x86-pci-conf1-design.md)。

> **2026-12-03 修订（HV-036，[H-187](https://linear.app/jamestam/issue/H-187)）：ABI 1.4，注入限流。**
> 新调用 `HC_VM_IRQ_THROTTLE`（`0x0406`，只限 Service VM），按规则 1 只加 minor。HSM 和 DM 这次不接：HSM 报告
> min(hypervisor minor, 自己的 3) = 1.3，所以两个 Linux gate 的版本期望不变；只有 host 和 SVM hcall 场景改成 1.4。
> 细节见 [HV-036 spec](../superpowers/specs/2026-12-03-hv036-irq-storm-throttle-design.md)。

> **2026-12-03 修订（HV-032，[H-183](https://linear.app/jamestam/issue/H-183)）：ABI 1.5，trace / log 缓冲区。**
> 新调用 `HC_SETUP_SBUF`（`0x0302`，只限 Service VM），按规则 1 只加 minor。参数：a1 = pCPU，a2 = 缓冲区 id（0 trace、1 log），
> a3 = GPA（0 = 注销）；值字是被替换那次登记的统计（`[31:0]` 丢弃数，bit 32 `HC_SBUF_STOPPED`）。新加进契约的共享布局：
> ACRN 的 `struct shared_buf`（64 字节头、magic `0x5aa57aa71aa13aa3`）、32 字节的 trace 条目、80 字节的 log 条目，都在 `include/sbuf.h` / `trace.h` 里，
> 由 `_Static_assert` 固定。这个调用**只在 debug 构建里分发**，release 构建返回 `HC_ENOSYS`；规则 1 本来就允许 hypervisor 对不认识的调用返回 ENOSYS，
> 消费者要按 ENOSYS 判断“没有 trace”。HSM 和 DM 这次不接：HSM 报告 1.3，两个 Linux gate 不变；host 与 SVM hcall 场景改成 1.5。
> 细节见 [HV-032 spec](../superpowers/specs/2026-12-03-hv032-sbuf-trace-log-design.md)。

> **2026-12-03 修订（HSM-011，[H-191](https://linear.app/jamestam/issue/H-191)）：HSM 接上 1.5，报告的 minor 升到 5。**
> HSM 现在调用 `HC_SETUP_SBUF`，并以 `/dev/acrn_trace_<pCPU>`、`/dev/acrn_hvlog_<pCPU>`（mmap，布局 `hsm_uapi.h` 的 `struct hv_hsm_sbuf`）交给用户态；
> 1.4 没有用户态接口，所以 HSM 的 `HV_HSM_ABI_MINOR` 从 3 直接到 5，报告规则不变（min(hypervisor, 5)）。按规则 1 只加 minor：
> 新设备、新的 uapi 布局，已有 ioctl 不变。release hypervisor 照样报告 1.5，但调用回 ENOSYS、没有设备：用户态判断有没有 trace 看设备是否存在。
> arm64 Linux gate 的期望改成 1.5；x86 的两个 gate 仍跑钉住的旧 `hsm.ko`（报告 1.3），重建 x86 镜像时一起改。
> 细节见 [HSM-011 spec](../superpowers/specs/2026-12-03-hsm011-trace-log-collector-design.md)。

> **2026-12-03 修订（HSM-010，[H-190](https://linear.app/jamestam/issue/H-190)）：ABI 1.6，HSM 的 ioeventfd / irqfd ioctl，hypervisor 跟着升号。**
> 新 ioctl `HV_HSM_IOCTL_IOEVENTFD`（24）、`HV_HSM_IOCTL_IRQFD`（25），按规则 1 加 minor。这是第一次**只有 HSM 有新东西**：HSM 报告
> min(hypervisor, 自己)，只升 HSM 的话用户态看到的仍是 1.5，规则 1 的“DM 按 minor 判断”就失效了。所以 hypervisor 的 `HC_VERSION` 也升到 1.6，
> **没有新调用**（与 1.4 只有 hypervisor 有新调用、HSM 不接对称；一个版本号覆盖三块契约，本 ADR 的选择）。DM 要求 minor ≥ 6 才把设备放到
> eventfd 上。期望跟着改：host、SVM hcall 场景、arm64 Linux gate 改 1.6；x86 的两个 gate 跑钉住的旧 `hsm.ko`，报告仍是 1.3。
> 细节见 [HSM-010 spec](../superpowers/specs/2026-12-03-hsm010-ioeventfd-irqfd-design.md)。

> **2026-12-04 修订（H-286，HSM-010 的 AMD 跟进）：irqfd 的 `LEVEL` flag，不加 minor。**
> `struct hv_hsm_irqfd` 的 flags 追加 `HV_HSM_IRQFD_FLAG_LEVEL`（`0x2`）：每次 signal 发 `HC_VM_IRQLINE(HIGH)` 而不是 PULSE，拉低仍由 DM 的
> `SET_IRQLINE(LOW)` 做（x86 的 virtio-pci INTx 是电平线，hypervisor 拒绝在电平线上 PULSE）。按规则 1 的精神这是追加，但**不升 minor**：
> 所有带 `IRQFD` 的 HSM（1.6 起）都对未知 flag 回 `-EINVAL`，DM 登记时就知道，不会静默错用；DM 不回退、与 HSM 同镜像发布（H-190 的决定）。
> 升到 1.7 要让 hypervisor 再无调用地升一次号，并改 host、SVM `hcall` 场景与两个 Linux gate 的期望，只把同一个失败提前。
> 以后的 flag 追加照此：只在旧 HSM 对它**不报错**、会静默按旧语义执行时才加 minor。
> 细节见 [H-286 spec](../superpowers/specs/2026-12-04-amd-virtio-pci-eventfd-design.md)。

> **2026-12-04 修订（HSM-009，[H-151](https://linear.app/jamestam/issue/H-151)）：ABI 1.7，运行期设备分配。**
> 新调用 `HC_DEV_ASSIGN` / `HC_DEV_DEASSIGN`（新模块 `HC_MOD_DEV 5`，`0x0500` / `0x0501`，只限 Service VM），新 ioctl
> `HV_HSM_IOCTL_ASSIGN_DEVICE`（26）、`DEASSIGN_DEVICE`（27），uapi `struct hv_hsm_dev`（vmid、MBZ flags、64 位设备 id：arm64 的 MMIO 基址、
> x86 的 BDF）。hypervisor 与 HSM 同时升到 1.7，按规则 1 只加 minor。期望跟着改：host、SVM `hcall` 场景、arm64 Linux gate 改 1.7；
> x86 的两个 gate 仍跑钉住的旧 `hsm.ko`（报告 min(7, 6) = 1.6）。H-118 预留了 `HC_MOD_VM` index 7、ioctl 28 与 1.8。
> 细节见 [HSM-009 spec](../superpowers/specs/2026-12-04-hsm009-ptdev-mgmt-design.md)。

> **2026-12-04 修订（H-118，HSM-003）：1.8，vCPU 亲和与实时 VM。** 按规则 1 追加：
> - 调用 `HC_VM_SET_AFFINITY`（`0x0107`，只有 Service VM 能调）：`(vmid, 每个 vCPU 一个字节的逻辑 pCPU 号, vCPU 数, flags)`，
>   flags 只有 `HC_AFFINITY_RT`。
> - `HC_VM_QUERY` 的返回字加 bit 48 = 实时。
> - ioctl 28 `HV_HSM_IOCTL_VM_SET_AFFINITY`，`HV_HSM_VM_QUERY_RT()`。
>
> 接在上面 1.7 之后。hypervisor（`HC_VERSION_MINOR`）、HSM（`HV_HSM_ABI_MINOR`）各一处，测试期望在 host 测试、SVM `hcall` 场景和 `run_linux_xvm_test.ABI`（x86 gate 也从这里导入）。
> 旧 DM 不发这个调用，行为不变；新 DM 遇到低于 1.8 的 HSM，`--cpu_affinity` 失败为 `ENOSYS`，不会静默忽略。x86 的两个 gate 换成本票重建的镜像（HSM 来自同一棵树），也报告 1.8。
> 细节见 [HSM-003 spec](../superpowers/specs/2026-12-04-hsm003-vcpu-affinity-design.md)。

> **2026-12-05 修订（MSI 直通/AMD，ADR-0044）：ABI 1.11，没有新调用。** `HC_VM_INJECT_MSI`（1.10）在 x86 上从 `ENOSYS` 变成可用
> （MSI 解码成 vLAPIC 投递），按规则 1 加 minor。只升 hypervisor（与 1.4 同一做法）：HSM 不接，报告 min(hypervisor, 10) = 1.10，
> 两个 Linux gate 的期望不变；host 测试与 SVM `hcall` 场景改 1.11。DM 不改（x86 的 `pci_msix_supported()` 仍为 false）。
> 细节见 [spec](../superpowers/specs/2026-12-05-hv061-amd-design.md)。

> **2026-12-10 修订（HV-064（Jira HV-276），ARM）：`HC_PTDEV_ASSIGN` 的 `PCI` flag，不加 minor。** flags 追加 `HC_PTDEV_PCI`
> （uapi `HV_HSM_PTDEV_PCI`，`0x2`）：a2 是目标持有的 PCI 功能，a3 为 0，必须同时置 `LEVEL`，两条线都由 hypervisor 按板子定；
> 功能没有 INTx 时回 `ENODEV`。这条照 H-286 的规则处理：旧 hypervisor 对未知 flag 回 `EINVAL`，DM 在绑定时就知道，所以不升号；
> HSM 原样转发 flags，`hsm.ko` 不改。x86 不支持这个 flag，回 `EINVAL`。
> 细节见 [spec](../superpowers/specs/2026-12-10-hv064-arm-intx-behind-port.md)。

> **2026-12-13、2026-12-15 修订：`HC_VM_SET_AFFINITY` 的 PMU、TEE flag，ABI 1.12、1.13。** flags 追加 `HC_AFFINITY_PMU`（`0x2`，1.12，只能和
> `HC_AFFINITY_RT` 一起给）与 `HC_AFFINITY_TEE`（`0x4`，1.13，VM 成为 OP-TEE 客户端；没有 OP-TEE 回 `EINVAL`，OP-TEE 没有空位在 1.13 回 `EBUSY`、1.14 起回 `ENOSPC`，见下一条），
> uapi 是 `HV_HSM_AFFINITY_PMU` / `HV_HSM_AFFINITY_TEE`。只升 hypervisor（与 1.4 同一做法）：HSM 原样转发 flags，`HV_HSM_ABI_MINOR` 仍是 10，
> 用户态看到的仍是 1.10；旧 hypervisor 对未知 flag 回 `EINVAL`，DM 在设置 affinity 时就知道。host 测试与 SVM `hcall` 场景改 1.12、1.13。
> 细节见 [PMU spec](../superpowers/specs/2026-12-13-arm-pmu-passthrough.md)、[TEE spec](../superpowers/specs/2026-12-15-dm-tee-client.md)。

> **2026-12-15 修订：新错误码 `HC_ENOSPC`（-6），ABI 1.14。** `HC_VM_SET_AFFINITY` 带 `HC_AFFINITY_TEE` 而 OP-TEE 没有空的 guest 位
> （OP-TEE 回 `ENOTAVAIL`）时，回 `HC_ENOSPC`，不再与 pCPU 冲突共用 `HC_EBUSY`（lifecycle 码 `VM_LC_ENOSPC`）。按规则 1 只加 minor：新错误码。
> HSM 把它映射成 `-ENOSPC`（`HV_HSM_HC_ENOSPC`），但 `HV_HSM_ABI_MINOR` 仍是 10，与 1.4、1.11–1.13 的先例一致：HSM minor 只跟它自己的 uapi
> 结构走，DM 不按这个 errno 做任何决定，只用来挑报错文字（`no room in OP-TEE for another guest`）。兼容性：旧 `hsm.ko` 配 1.14 的 hypervisor
> 把 -6 报成 `-EIO`，VM 照样被拒；新 `hsm.ko` 配旧 hypervisor 永远看不到 -6。host 测试与 SVM `hcall` 场景改 1.14。
> 细节见 [spec](../superpowers/specs/2026-12-15-tee-no-room-error.md)。

> **2026-12-25 修订：`HC_PTDEV_ASSIGN` 可以回 `HC_EBUSY`，不加 minor。** 线是从另一个 VM 释放的、那个 VM 可能还持有它的硬件链接副本（arm64：一个正在运行的 vCPU 仍把它列成 HW=1 LR）时，把线给别的 VM 回 `HC_EBUSY`，意思是“稍后重试”；绑回原来的 VM、来自已销毁 VM 的线从不回；PCI 形式（`HC_PTDEV_PCI`）在同样情况下回 `EINVAL`。`EBUSY`（-5）是已有的错误码，调用号、参数含义都不变，所以不是规则 1 的“新错误码”。hsm.ko 原样映射成 `-EBUSY`。按 RED 的调用方核查，DM 只在 VM 处于 CREATED 时 assign，拿到的线要么没绑过、要么来自已销毁的 VM，实际遇不到；PCI 形式的 `EINVAL` 让 DM 当作“MSI only”放弃 INTx，是安全失败，记为已知缺口。DM、hsm.ko 与门禁镜像都不改。x86 从不回。细节见 [spec](../superpowers/specs/2026-12-25-arm-pt-lr-withdraw.md)。

## Considered Options

- **一个版本号覆盖三块契约（选中）**：三块总是一起演进（新调用通常配一个新 ioctl），分开计数只会多出
  组合矩阵。ACRN 同样只有一个 hypervisor API 版本。
- **hypercall、io_req、uapi 各自版本化**：否决。现在没有任何一块会单独发布；拆开后 DM 要同时比对三个版本。
- **冻结前先补 MSI、错误/超时语义**：否决。MSI 号已保留、形状已定；超时与 DM 崩溃恢复是 DM-001/DM-010
  的事，冻结不等它们，届时按 minor 追加。
- **v1 以后不再接受 HSM 与 hypervisor major 不同**：选中（HSM 加载时检查）。DM 只与 HSM 对话，不直接查
  hypervisor，所以只需要在 HSM 这一处检查。

## Consequences

- **0.x 时代结束**：此后改已有调用就是 major 变更，代价高；新需求一律设计成追加。
- **测试期望固定在 1.0**：host、SVM hcall 场景与 Linux gate 都断言 1.0；以后加 minor 时这三处一起改。
- **端到端用例**（Linux gate，XL-005）：VM1 两个 vCPU 同时访问 MMIO，覆盖 trap → io_req → upcall → HSM →
  用户态 DM → COMPLETE → DONE → vCPU 恢复整条链路，DM 必须答完 32 个请求并看到两个槽。它不断言两个请求
  在时间上真正重叠（TCG 下很可能重叠，但不保证）。
- **已知缺口不阻塞冻结**：DM 崩溃后请求无主（HSM-007/通用 的 ponytail，DM-001）、设备级直通归属
  （HSM-009）、MSI（`0x0403`）——都能按 minor 追加解决；arm64 线上编码不合规（见上）不在契约内。
- **HSM 加载时发 hypervisor 调用**：下面没有 hypervisor 时加载会出错；本应先查 arm64 的调用通道，但受上面的
  PSCI_FEATURES 缺口限制，`hsm.c` 处有 `ponytail:`。
- **AMD/Intel**：复用同一套号码与 uapi，只实现自己的陷入编码；不需要新 ADR。
- 2026-12-26 补：`HC_VM_IRQLINE` 与 `HC_VM_INJECT_MSI` 在目标 reset / destroy 进行中也回 `ENODEV`（以前可能落进拆除的窗口里投递成功）。错误码与参数不变，不升版本号。见[hypercall 随机测试](../superpowers/specs/2026-12-26-hypercall-fuzz.md)。
- 2026-12-26 补：`IO_REQ_STOP` 对不属于调用 fd 的 DM 模式消费者回 `EPERM`（以前会停掉它），`IO_REQ_WAIT` 拷出失败时请求退回队列。参数不变，HSM 的 ABI 版本号不变。见 [HSM 随机测试](../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)。
