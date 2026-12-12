# DM 拉起的 VM：RAM 按连续段映射，大页时用 2 MB 块

日期：2026-12-12 · 架构：通用 + ARM64（x86 遍历器不改） · 范围：`hypervisor/common/hypercall/`、`hypervisor/arch/arm64/mmu/`、DM

## 背景与决定

DM 拉起的 VM（VM2）的 RAM 由 Service VM 里的 DM 分配，HSM 固定后经 `HC_VM_MEM_REGION` 交给 hypervisor 映射（ADR-0038）。
映射是逐页的，原因有两层：

- 通用层对调用方范围的每一页翻译后，各调一次 arch；
- arm64 的 `stage2_region_op` 即使收到长范围，也按 4 KB 一页调 `s2_map`（代码里的 `ponytail:`）。

后果：VM2 的每 2 MB RAM 占一张叶子表。Stage-2 和 SMMU 两个页表池都静态放在 2 MB 的 EL2 镜像里（`linux_smmu` 为
192 + 80 页），VM2 的 RAM 实际被页表池卡在 128 MB 左右。RK3588 上的实时 VM 需要更多内存。DM 那边也有同一条 `ponytail:`
（「guest RAM 变大时用 hugetlb 和 2 MB 块映射」）。

决定（2026-12-12）：这项工作是本仓库自己定的范围（Jira 里没有对应的票；不新建 issue，进展记在 epic HV-2「内存虚拟化」的评论里）。
时间盒 1 天，分两片：

1. **第 1 片（本片）**：hypervisor 一侧按连续段映射。通用层仍逐页翻译（页是否归调用方，靠的就是这一步），PA 连续的一段合成一次
   arch 调用；arm64 Stage-2 对整段调一次 `s2_map`。`s2_map` 全有或全无，IPA 与 PA 同按 2 MB 对齐的部分用 2 MB 块。
   SMMU 镜像（`iommu.c` 的 `mirror`）和 x86 的 NPT/EPT 遍历器原本就按段、按对齐取块，不改。
2. **第 2 片**：门禁内核开 `CONFIG_HUGETLBFS`（顺带开 `ARM64_PSEUDO_NMI` 与 `MAGIC_SYSRQ`，模块只需重编一次）；DM 对
   VM2 的 RAM 先试 `MAP_HUGETLB`，拿不到再退回 4 KB 匿名页；EL2 shell 加一个页表池用量命令，test-linux 断言 VM2 的 RAM 用的是块。

设计模式：不新增结构。通用层与 arch 的分工（arch 钩子 `vm_arch_mem_region`）不变，只把每次调用的粒度从「页」放宽为「物理连续段」。

## 设计（第 1 片）

- `hypercall.c`：MAP 循环每次从当前页起逐页翻译，直到 PA 不再连续、或范围结束、或 IPA 到了下一个 2 MB 边界、或下一页
  翻译失败，然后对这一段调一次 `vm_arch_mem_region`。2 MB 边界截断让一次调用至多写一个块（或 512 个页表项）：目标的表锁
  也被 `vits_inject_msi`（含 EL2 中断里的直通 LPI）、OP-TEE 中介和 `HC_VM_GPA2HPA` 拿，持锁时间不能随段长增长（与
  `stage2_clean_ram`「每次只持一个 2 MB」同一规则）。代价是放弃 1 GB 块。失败时（翻译失败或 arch 失败）照旧 UNMAP 本次已映射的前缀。前缀由整段组成，覆盖它建的每一个块，
  所以回滚不需要拆块。
- `stage2.c`：MAP 改为一次 `s2_map`；删掉只为逐页回滚存在的 `stage2_rollback`。
- 之后对块内一部分的 UNMAP 或 PROTECT 照旧由 `s2_split_at` 拆块；拆块要表页，池满时返回 EBUSY。HSM 的 UNSET 和
  SET 失败时的回滚都按段边界做，段边界不会切到块内，所以不会拆块。
- 波及面：x86 的 DM 拉起 VM 在对齐的连续段上也会得到 2 MB 叶子（NPT/EPT 遍历器原本就支持），部分 UNMAP/PROTECT 同样可能
  EBUSY；arm64 的设备映射（`pt_mmio.c` 的 `vm_arch_dev_assign`、`pci_vdev.c` 的 BAR 映射）对齐时成为 Device 块，解映射用
  同一范围，不拆块。

## 设计（第 2 片）

- 门禁内核：`HUGETLBFS`，同时开 `ARM64_PSEUDO_NMI`、`MAGIC_SYSRQ`（关 `MAGIC_SYSRQ_SERIAL`），一次换镜像、一次重编模块。
- `guest/initramfs-init.sh`：VM0 启动时写 `vm.nr_hugepages = 64`（一个 128 MB 的 VM2）。VM0 有 768 MB，预留 128 MB 不影响
  其余场景；放在启动时是为了赶在内存碎片化之前。
- DM `vm_setup_memory`：RAM 大小是 2 MB 整数倍时先 `mmap(MAP_HUGETLB)`，失败（预留不够）退回 4 KB 匿名页，用大页时打一行
  `dm: vmN: RAM in 2 MB pages`。去掉这里的 `ponytail:`。
- 新 arch 钩子 `vm_arch_table_pages(&total)`：二级页表池的已用页数和池大小（arm64 `s2_pool`、AMD `npt_pool`、Intel
  `ept_pool`）；EL2 shell 新命令 `pools` 打印它。只读、无锁、近似值，够观察用。
- 设计模式：钩子沿用现有 arch 钩子表（策略式的编译期绑定），不新增结构。

## 验证

- host `hypercall_test`：连续 PA 的范围只调一次 arch，PA 是第一页的；后面一页不归调用方时，回滚整段；PA 零散时仍一页一次，
  中途失败的回滚用这种情况测；PA 连续但跨 2 MB IPA 边界时分两次调用，第二次失败时回滚第一段。变异：只换回
  `hypervisor/`，5 条断言 FAIL；去掉 2 MB 截断，跨边界的断言 FAIL。
- `s2_test` 已覆盖 `s2_map` 的块选取、全有或全无与拆块。
- 门禁：`make test-linux`（DM 拉起 VM2，映射、解映射、销毁和重来），x86 SVM/VMX（同一通用层）。
- 第 2 片：test-linux 在 DM 拉起 VM2 前后各读一次 `pools`，断言 VM2 的 RAM 新增表页 < 32（实测 4），DM 日志恰有一行
  `RAM in 2 MB pages`。反证：去掉 init 里的预留，同一断言 FAIL，VM2 占 68 个表页。`--launch-test` 两轮 128 MB 由 1.9–2.4 s
  降到 0.8 s。

## 不做

- 第 1 片本身不改变 VM2 的表页用量：DM 的 4 KB 匿名页物理上多半不连续。块映射的观察和断言在第 2 片。
- 1 GB 块：每次调用至多 2 MB，用不上；门禁规模下 hugetlb 的 1 GB 页本来也用不到。需要时把截断改到 1 GB 并同时给持锁
  时间另找上界。
