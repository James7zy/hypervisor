# DM 拉起的 VM：槽位启动方式与 Service VM 提供的 RAM

> **Status:** Accepted（架构师，2026-12-02；关卡①设计评审 approve with changes，已并入）。**归属:** DM-004/通用
> （[H-239](https://linear.app/jamestam/issue/H-239)），批次 DM-Core 动态部分。**前提:** [[0037-vm-lifecycle-state-machine]]、
> [[0036-service-vm-peer-ram-window]]、HSM-004（`HC_VM_MEM_REGION`）。

到 HSM-002 为止，所有 VM 都由 hypervisor 在启动时按 `vm_configs[]` 建好并运行，RAM 是 hypervisor 划给每个槽位的物理
分区（`ram_pa`）。ACRN 的模型里，post-launched User VM 的内存由 Service VM 里的 DM 分配（`vmmapi.c` 的
`vm_setup_memory` + `hugetlb.c`），经 HSM（`ACRN_IOCTL_SET_MEMSEG`）登记，hypervisor 映射进它的 EPT。DM-Core 动态部分的
出口要的就是这条路。

**Decision:** 槽位多一个装载方式（ACRN `load_order`）；post-launched 槽位启动时保持 EMPTY、没有 RAM 分区，它的 RAM 由
Service VM 用户态分配的页提供，经新的 HSM ioctl 固定并登记进它的 Stage-2。

## 规则

1. **装载方式**：`vm_config.load_order`，默认 0 = 静态（现状）；`VM_LOAD_POST_LAUNCHED` = 由 DM 拉起。post-launched 槽位：
   - `vm_init` 照常给每个槽位设 vCPU 归属 / 下标 / OFF、virq 与认领、vuart、io_req 页；**不 create / start**，`lc` 保持 EMPTY；
   - `stage2_build` 不映射 RAM，等价自检期望 RAM 字节为 0；它不能被当作对端（`peer_config` 拒绝）；
   - `ram_pa` 不用；`mem_base / mem_size` 是**被强制的** guest RAM 窗口（规则 4）。
2. **Linux profile 增加槽位 2（VM2，`CONFIG_NR_VMS=3`）**，post-launched：VMID 3、vCPU 亲和 pCPU {2,3}（今天空闲；x86 板子曾放在 {4,5}，见 2026-12-02 XL-020 修订，2026-12-16 回到 {2,3}）、
   有 vuart、无 upcall、无设备窗口；窗口 `0x4000_0000` + 128 MB、入口 `0x4008_0000`（DM-002/ARM 改为 `0x4000_0000`，见文末修订）、`bootinfo_ipa 0x4200_0000`（与
   Linux VM 同一布局，DM-002/ARM 不必改配置）。ponytail：布局归 DM-004/ARM（H-241）。本票**不**给 VM2 设备树或 QEMU
   装载项（归 DM-002/ARM，镜像由 DM 装进自己的缓冲区）。`[2]` 用 `CONFIG_NR_VMS > 2` 守住；x86 桩补占位宏。VM1 仍是
   静态的，现有 gate 不变；批次出口改为“DM 运行期创建的 VM2 进入 shell”。
3. **Service VM 的 RAM**：VM0 用自己的板级宏（`BOARD_SERVICE_RAM_SIZE`）增到 768 MB（PA `0x8000_0000`–`0xB000_0000`，
   与 VM1 的 `0xC000_0000` 不重叠；QEMU 装载地址都在其中）；设备树的大 memory 节点放在 `#if HV_VM == 0` 下，VM1 仍是 256 MB。
4. **hypervisor `HC_VM_MEM_REGION`**：目标可以是 CREATED（尚未运行，生命周期锁下；VMID 在 create 时已失效），或已暂停
   **且**静默的 STARTED；EMPTY 明确返回 EINVAL。目标是 post-launched 时，MAP 必须落在 `[mem_base, mem_base+mem_size)` 内
   （只对 post-launched：HSM-004 的 gate 在 VM1 窗口外的 `0x5000_0000` 做映射）。
   2026-12-26 补：HSM 的测试用 `MEM_REGION` ioctl 以前对 CREATED 的目标也等暂停，约 200 ms 后回 EBUSY；现在只对 STARTED 的等，CREATED 的直接交给 hypervisor（[HSM 随机测试](../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)）。
5. **HSM `HV_HSM_IOCTL_SET_MEMSEG`**（ACRN 同名；`{vmid, attr, user_vm_pa, vma_base, len}`）：
   - 信任边界校验：页对齐、`len > 0`、不溢出、`len` ≤ 1 GB；属性固定（RWX、写回）。
   - `pin_user_pages_fast(FOLL_WRITE | FOLL_LONGTERM)`（页数组 `kvmalloc`）；把 VM0 GPA 连续的页合并成一段，每段一次
     `HC_VM_MEM_REGION MAP`；不等静默（CREATED 的目标本就不运行），EBUSY 视为失败。
   - 全有或全无：失败时 UNMAP 已映射的段，再解除固定；UNMAP 也失败则保留固定（宁可泄漏，不能让 VM 还能写的页回到 VM0）。
   - 每个 vmid 一条记录；已有记录时再次 SET_MEMSEG 返回 EBUSY（ponytail：每个 VM 一段）。
   - **只在 `VM_DESTROY` 成功之后解除固定**（`unpin_user_pages_dirty_lock(..., true)`）；模块卸载时只有查询到 lc 为 EMPTY
     才解除，否则告警并保留。新 `mem_lock` 覆盖整个 SET_MEMSEG，以及 DESTROY 的 hypercall + 解除固定；锁序
     `consumer.lock` → `mem_lock`。
   - DM 死掉后固定仍在（VM 比 DM 活得久，与 H-245 一致），~~但新 DM 拿不回这块内存，只能销毁 VM——已知缺口~~。
     2026-12-24 补：`hyper-dm --vmid N --reclaim` 销毁这样的 VM，destroy 成功后 HSM 解除固定，RAM 回到 Service VM；
     新 DM 仍然不能接管死掉的 DM 的设备（[报告](../reports/2026-12-24-dm-reclaim.md)）。
6. **DM**：分配放进已有的 `vm_setup_memory`（ACRN 的位置；本仓库的 `mem.c` 是 DM-010 的 MMIO 表）：静态 VM 仍用对端
   窗口；post-launched VM 用 `mmap` 分配并 SET_MEMSEG，照样填 `ctx->ram / ram_gpa / ram_size`。生命周期只加薄的 ACRN
   同名封装（`vm_create / vm_run / vm_pause / vm_destroy`，各一次 ioctl）；策略归 DM-003——这是有意、有界的范围扩张。
7. **页粒度**：沿用 4 KB 逐页映射；128 MB ≈ 66 个表页（池 256 页，合计约 75）。每页一次 TLBI 的开销在片 B 实测；
   ponytail：GB 级 RAM 或 2 MB 大页时改块映射 / hugetlb，或对 invalid→valid 映射省掉 TLBI。
8. **验收**（不依赖 Linux）：DM 创建 VM2、映射 128 MB、在入口写一段代码（把魔数 8 字节对齐地存到 RAM 最后 8 字节，
   然后 `b .`）、启动；DM 以 `volatile` 读、5 秒超时，在自己的缓冲区里看到魔数——证明 VM2 的 RAM 窗口首页（入口）与末页
   都映射到了 DM 的内存。然后暂停到静默、销毁（HSM 解除固定），**整个循环再做一次**（证明记录已清、表页已还）。
   启动时 `vm_list` 里 VM2 是 `2 2-3 halted`。

## 片 B 落地说明（2026-12-02）

规则 5、6、8 在片 B 实现（HSM `SET_MEMSEG`、DM `vm_setup_memory` 的拉起分支与 `--launch-test`）。补充：
- `attr` 必须为 0：属性固定为 RWX、写回。
- 合并的是 **VM0 GPA 连续**的页段（hypervisor 对每一页自己再翻译），不要求主机物理地址连续。
- HSM 看不到 `load_order`：对静态 VM（如已暂停静默的 VM1）也接受，页一直固定到那个 VM 被销毁——DM 是可信的 root，记为已知行为。
- 回滚失败时页仍记在该 VM 名下（不再登记新段），之后的 DESTROY 成功时照常释放。
- 规则 7 的开销：gate 计时两轮 128 MB 共约 1.4 s（见片 B 报告），逐页映射在此规模下不是瓶颈。

## DM-004/ARM 修订（2026-12-02）

规则 2 的“布局归 DM-004/ARM”已落地：VM2 的布局与设备树由 DM 在运行期给出（[[0039-dm-builds-arm-guest-device-tree]]），
`vm_configs[2]` 仍决定入口与 `x0`，两者由 host 测试保持相等；镜像装载仍归 DM-002/ARM。

## DM-002/ARM 修订（2026-12-02）

- VM2 的入口改为 RAM 起点 `0x4000_0000`：`booting.rst` 要求 Image 在 2 MB 对齐的基址 + `text_offset`（今天为 0）。静态 VM
  仍是 `0x4008_0000`（能跑，内核自己重定位；不在本票改）。
- `guest_insn_fetch` 的缺口已关：post-launched VM 的取指窗口换成 Service VM 的分区，与 `HC_VM_MEM_REGION` MAP 的来源边界
  （只能是 Service VM 自己的 RAM）一致。
- 2026-12-14：qemu_virt 的静态 VM 也改为 RAM 起点 `0x4000_0000`，消除 `Kernel image misaligned at boot` 警告（[spec](../superpowers/specs/2026-12-14-guest-image-align.md)）。RK3588 仍是 `0x4008_0000`，要和上板脚本一起改。

## HV-035 修订：销毁后清零（2026-12-03，[H-186](https://linear.app/jamestam/issue/H-186)）
- **谁清、何时清**：DM 在 `launch_stop` 里清。`VM_DESTROY` 成功之后、`munmap` 之前，把 DM 拉起的 VM 的 RAM 整块写零。这时
  hypervisor 已拆掉 Stage-2，HSM 也已解除固定。**在哪清**与 ACRN 相同：DM 的 `vm_unsetup_memory`，hypervisor 的 `shutdown_vm`
  不清。**何时清**有意不同：ACRN 在 VM 暂停后、destroy 之前清，而且不看 destroy 的结果；我们在 destroy 成功之后清，这时
  任何 vCPU 和 DMA 都已碰不到这块 RAM。
- 2026-12-28 补：DM 的 `launch_stop` 发现 VM 已被别的进程销毁时，不再 DESTROY，但照样清零并解除映射自己的 RAM（那次销毁已拆掉 Stage-2）。
- **不清的情况**：destroy 失败（VM 原样留下，可能还在跑）、DM 退出但不销毁 VM（`vm_close`，VM 比 DM 活得久），以及静态 VM
  的对端窗口（`launched` 为 0）。这三种情况下 VM 还用着这块内存。还有一种：VM 被别人销毁，例如 DM 被 SIGKILL 之后由
  `hsm_test vmop destroy` 销毁（2026-12-24 起也包括 `hyper-dm --reclaim`，见[报告](../reports/2026-12-24-dm-reclaim.md)）。这时 HSM 解除固定时不清零，页不经清零回到 Service VM。考虑过、没有采用的做法：在 HSM 的
  `hsm_memseg_release` 里、`unpin_user_pages_dirty_lock` 之前逐页清零。它能覆盖所有销毁路径，也不需要 EL2 映射，但要改
  GPL 模块里的释放路径，而且与 ACRN 的位置不一致。Service VM 是可信的，Linux 也会把匿名页清零后再交给用户态，所以这一种
  记为已知缺口。
- **为什么不放在 hypervisor**：这块 RAM 是 Service VM 的页，销毁后回到 Service VM 手里，而 Service VM 是可信的，下一个 VM 的
  RAM 也由它分配。hypervisor 清零要在 EL2 映射这些页，与 HV-038（EL2 默认不映射 guest 内存）方向相反。Linux 给用户态的
  匿名页本来就会清零，DM 这一步是为了不依赖分配器策略（例如以后换成 hugetlb，规则 7）。
- **reset 不清**：重启的是同一个 guest，DM 随后重新装载镜像；与 ACRN 的复位路径相同。
- **静态槽位的分区**（hypervisor 划给 VM1 的 `ram_pa`）：销毁后再 create，新的一次仍会看到旧内容；但这块分区只给同一个槽位
  用，而今天 re-create 的静态 VM 靠的正是留在里面的镜像。清零要与重新装载一起做，归 [H-247](https://linear.app/jamestam/issue/H-247)。
- 验证：`vmmapi_test` 的 `test_scrub`（memfd 双映射：destroy 成功全为零；destroy 失败、静态 VM 都不变）；Linux gate 的两轮拉起和 `poweroff` 销毁都会执行这条路径。

## H-284 修订：PCI MMIO 窗口与多段（2026-12-04，DM-016b）

规则 4 与规则 5 各改一处，ABI 升到 1.9。见 [spec](../superpowers/specs/2026-12-04-dm016b-ivshmem-share-design.md)。

- **规则 4（目标范围）**：post-launched VM 的 MAP 落在 RAM 窗口 `[mem_base, mem_base + mem_size)` **或** DM 声明的 PCI MMIO 窗口
  `[mmio_base, mmio_base + mmio_size)` 之内，整段落在其中一个窗口里；两者都不在仍是 EINVAL。**来源检查不变**：每页用调用者自己的
  Stage-2 翻译，必须在 Service VM 已配置的 RAM 内。
- **窗口怎么声明**：新 hypercall `HC_VM_SET_MMIO_WINDOW`（`HC_NR(HC_MOD_VM, 8)`；a1 vmid、a2 base、a3 size），HSM ioctl 30
  `VM_SET_MMIO_WINDOW`。只对 CREATED 的 post-launched VM（静态 VM EPERM，其他状态 EINVAL）；页对齐、不回绕；size 0 撤销。写进
  create 时取得的配置副本 `launch_cfg`（与 HSM-003 的亲和同处），下一次 create 恢复板级默认值（无窗口）。DM 的 PCI 核心在
  `launch_create` 里声明自己的 BAR 窗口。考虑过、没有采用：`MEM_REGION` 的空闲 op 值（页表编辑与策略声明的生命周期规则不同）、
  板级静态字段（布局归 DM，ADR-0039）、给 `SET_MEMSEG` 加 type（hypervisor 仍需知道窗口）。
- **规则 5（HSM）**：每个 VM 至多 4 段，与已有段 GPA 重叠或满了都回 EBUSY；新增 ioctl 29 `UNSET_MEMSEG`（ACRN 同名）：只接受与某段
  完全相同的 `(user_vm_pa, len)`，先 UNMAP，**成功后**才解除固定，失败不变。“一个 VM 一段”的 `ponytail` 取消。
- **与 ACRN 不同**：ACRN 的 MAP 目标只受 EPT 地址宽度限制，`UNSET_MEMSEG` 不解除固定（等 VM 销毁）。
- **已知缺口**：arm64 真机上 guest 若用 Device 属性映射 BAR2，与 Service VM 的可缓存映射属性不一致（QEMU 看不出）；映射仍固定 RWX。

## 设计模式
- 选用：一个配置判别量（ACRN `load_order`）；回滚复用 MEM_REGION 已有的全有或全无，加 HSM 的段列表。
- 放弃：Strategy / 函数指针式的“RAM 提供者”（只有两种情况，`vm_init` 与 `stage2_build` 各一个分支）；Command 式撤销日志。

## Considered Options

- **Service VM 提供 RAM（选中）**：与 ACRN 一致，DM 掌握 guest 内存。代价：VM0 要更多内存；HSM 固定页、销毁后释放。
- **hypervisor 槽位分区（bao / Jailhouse 式）**：最简单；否决：偏离 ACRN 目标模型，DM-004 票面就是 ACRN 做法。
- **把 VM1 改成 DM 拉起 / 运行期改配置**：否决（当前）：要么打掉现有静态 VM1 的 gate 用例，要么改已冻结的 ABI 1.2
  `HC_VM_CREATE` 编码；都不更小。
- **VM2 只给 64 MB、VM0 不变**：否决：DM-002 要把 VM2 的 Image 放进 VM0 的 rootfs，256 MB 太紧。
- **2 MB 块映射 + hugetlb**：推迟（规则 7）。

## Consequences

- Linux profile 3 个 VM：io_req 页、vuart、`vm_list` 多一项；pCPU 2–3 第一次有 vCPU（与 `svm_dual` 的 VM1 同样路径）。
- 被固定的页属于可信的 Service VM；VM2 销毁后它的 Stage-2 拆除（HV-045/ARM），HSM 才解除固定。
- **已知缺口**（记录，不在本票修）：~~`guest_insn_fetch` 只认槽位分区~~（DM-002/ARM 已修），DM 提供的 RAM 上 ISV=0 的 MMIO 会停住 vCPU（DM-002/ARM
  修：post-launched 槽位接受 Service VM 分区内的 PA）；~~io_req 消费者只有一个（DM 不能同时服务 VM1 与 VM2）~~（已由 [每 VM 一个消费者一片](../superpowers/specs/2026-12-13-hsm-per-vm-consumers.md) 补上）；DM 重启后拿不回
  VM 的 RAM；块映射 / hugetlb；逐页 TLBI；真机缓存维护（DM 写入后启动前清 D-cache 到 PoC、作废 I-cache；guest MMU 关闭时的
  写读回前失效）。

## 分片与估计

- **片 A（hypervisor，约 1 天）**：规则 1–4；host 测试（post-launched 配置建表、对端拒绝、CREATED 时 MEM_REGION、窗口外
  EINVAL、EMPTY EINVAL）；关卡②含 `make test-linux`（Linux profile 变了）。
- **片 B（HSM + DM，约 2 天）**：规则 5、6、8；Linux gate 的两轮“DM 创建 VM2 并看到魔数”。
- 范围锁：hugetlb、块映射、VM2 的设备树与 Linux 启动、多消费者、DM 重新附着、`guest_insn_fetch`、真机缓存维护都不在本票。

**修订（2026-12-02，XL-020）**：x86 板子把 VM2 放在 pCPU {4,5}（`BOARD_DM_VM_VCPU_PCPU`，板子有 6 个 pCPU），不与 VM1 共用。原因是两个 Linux VM 在一个 pCPU 上交替时 QEMU TCG 上 host 会崩溃（H-260）；修好后回到 {2,3}。arm64 不变。

**修订（2026-12-16）**：x86 的 VM2 回到 pCPU {2,3}，VM1 回到与 VM0 共用的 {0,1}，板子缩回 4 个 pCPU（`-smp 4`），与 arm64 相同。解除条件“gate 用的 QEMU 带上修复”已满足：所有 QEMU 门禁都在 D 上跑，D 的 QEMU 带着修复。见[报告](../reports/2026-12-16-x86-shared-pcpu.md)。

## 块映射修订（2026-12-12）

规则 7 的「沿用 4 KB 逐页映射」改为：`HC_VM_MEM_REGION` 的 MAP 仍用调用方的 Stage-2 逐页翻译（页是否归调用方，靠的就是这一步），
但把 PA 连续的一段（至多到下一个 2 MB IPA 边界，持锁有上界）合成一次 arch 调用；arm64 Stage-2 对整段调用一次 `s2_map`。`s2_map` 本身全有或全无，IPA 与 PA 同按 2 MB
对齐的部分用 2 MB 块。x86 的 NPT/EPT 遍历器原本就这样做。之后对块内一部分的 UNMAP/PROTECT 照旧拆块，拆块要表页，可能
EBUSY（ENOMEM）。DM 的 RAM 仍是 4 KB 匿名页，物理上多半不连续，所以这一步本身不改变 VM2 的表页用量。随后 DM 先试 `MAP_HUGETLB`（Service VM 启动时预留 64 个 2 MB 页），拿不到再退回
4 KB 匿名页：门禁里 VM2 的 128 MB 从 68 个表页降到 4 个。
见 [spec](../superpowers/specs/2026-12-12-mem-region-runs.md)。

## OP-TEE 客户端 RAM 修订（2026-12-15）

规则 4 加一条：目标~~的 `vm_config.tee` 为真~~（登记了的 OP-TEE 客户端）且处于 STARTED（含暂停）时，与 `[mem_base, mem_base+mem_size)` 重叠的
MAP、UNMAP、PROTECT 一律回 EBUSY，表和 IOMMU 都不动。OP-TEE 会一直持有客户端共享内存的物理地址，直到 `VM_DESTROYED`；这期间页不能回到
Service VM。CREATED 不受限（DM 先登记再 MAP RAM；复位先发 `VM_DESTROYED` 再重新登记），PCI MMIO 窗口（ivshmem BAR）不受限。
arm64 的中介层也只把 RAM 窗口内的 IPA 交给 OP-TEE。EBUSY 本是已有的答复，ABI 不变。见 [spec](../superpowers/specs/2026-12-15-tee-client-ram-pinned.md)、
[报告](../reports/2026-12-15-tee-client-ram-pinned.md)。

> **2026-12-26 补：** 客户端判定改为 `vm_tee_client`，板级配置的静态客户端也受这条规则保护；原来只看 `vm_config.tee`，Service VM 能收回静态客户端登记给 OP-TEE 的页（[spec](../superpowers/specs/2026-12-26-optee-med-fuzz.md)）。

> **2026-12-28 补：** 规则 4 再加一条：目标持有能 DMA 的直通设备时，碰到 RAM 窗口、没有 W 的 MAP 和 PROTECT 回 EBUSY；造过这种只读页的 VM 分配设备也回 EBUSY，直到销毁。域是读写的，设备会写只读页（[ADR-0043](0043-arch-iommu-dma-isolation.md) 文末，[spec](../superpowers/specs/2026-12-28-dma-permissions.md)）。

> **2026-12-30 修订（规则 2、7）：第二个由 DM 拉起的 VM。**
> - arm64 的 Linux profile 有 4 个槽位（`CONFIG_NR_VMS=4`）。槽位 3 是 post-launched，VMID 4，其余与槽位 2 相同，默认 pCPU 也同为 {2,3}，按时间片共享。x86 仍是 3 个槽位。
> - **上限是 2 个由 DM 拉起的 VM**，编译期决定。第三个要先裁定运行期配置（公开 ABI）；调度队列也已用满 16 项。
> - **pCPU 先占者得**（所有架构）：由 DM 拉起的 VM 从 `VM_SET_AFFINITY` 或 `VM_START` 成功起占有它的 pCPU，跨过复位，直到销毁。只创建的 VM 不挡别人。实时 VM 占有的 pCPU，后来的 VM 在 `SET_AFFINITY` 或 `START` 得到 EBUSY。返回码和 ABI 版本不变。
> - **RAM**：Service VM 默认只留 64 个 2 MB 大页，够一个 VM。第二个退回 4 KB 页，最多 32768 次映射，每次一轮广播 TLBI。要避免，先把 `nr_hugepages` 设为 128。对实时 VM 的影响见 [spec](../superpowers/specs/2026-12-30-second-dm-vm.md) 第 3.4 节。
> - **表池**（smmu profile，两个 VM 都用零散 4 KB 页的估算）：Stage-2 约 146 页，共 192；SMMU 约 154 页，共 160，且不得大于 `CONFIG_PGTABLE_POOL_PAGES`（编译期断言）。
