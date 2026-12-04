# HV-045/Intel：VM 建立 / 销毁 / 复位（EPT 根、VPID、VMCS 复位）

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。约 3.5 小时（含两次 rebase），在时间盒内。
**Linear**：H-277（HV-045/Intel）；AMD 对应 H-253（[HV-045/AMD spec](2026-12-02-hv045-amd-vm-lifecycle-design.md)），前置 H-276（[HV-058 spec](2026-12-04-hv058-vmx-base-design.md)）。
基线：develop cefa6ec（含 H-278 的 EPT 编辑与 H-279 的中断注入，[HV-046/Intel spec](2026-12-04-hv046-intel-design.md)）；开工时在 2a6fa43 上，交付前两次 rebase。
**时间盒**：6 小时（2026-12-04 07:40 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：Intel（`hypervisor/arch/x86/vmx/`）。AMD 只改 `common/vintr.c` 的一行注释；arm64 不改。
**ABI**：不变。
**风险**：R3（TLB 标签、VMCS 在 pCPU 之间的归属、VM 销毁后的残留状态）。

## 目标

通用 VM 状态机（ADR-0037）在 VMX 上可用：Service VM 的 PAUSE / RESET / DESTROY / CREATE 循环不漏 EPT 页，销毁后重建的 VM 能再跑；
开启 VPID（每个 vCPU 一个，复用时 INVVPID）；处理 H-276 交接的“VMCS 销毁时不 VMCLEAR”。

验收：`lifecycle` 场景（复位、20 次建-跑-毁、300 次建-毁、最后再建再跑）在 `make test-x86 X86=vmx` 下连续三次全绿；SVM 侧不回退。

不在范围：Linux guest（H-280）、VT-d。EPT 编辑（H-278）与中断注入（H-279）已合入。

## 现状（读代码核实）

- `vm_arch_create` 已是 svm.c 的同构版本：先查 vmid（非零、唯一）与 APIC 页重叠，再 `x86_vm_boot_prepare`，再建 EPT，最后 `x86_vm_pt_assign`。
  `vm_arch_destroy` 拆 EPT、还根页。H-278 之后 EPT 由 `svm/npt.c` 的通用 walker 按 `ept_fmt` 建，编辑后给每个 vCPU 记 `ept_stale`，
  下次进入前在本 pCPU 上 INVEPT（单上下文 INVEPT 也清 combined 映射，不分 VPID，所以开 VPID 不影响它）。
- `vcpu_arch_reset` / `vcpu_arch_destroy` 只写内存（`struct vmx_vcpu`），末尾调 `x86_vcpu_reset` / `x86_vcpu_destroy`。VMCS 由
  `vcpu_arch_load` 在 vCPU 绑定的 pCPU 上 VMCLEAR → VMPTRLD → 全量写；调度器在每次复位后（`launched == false`）都走 load。
- 复位状态已是 32 位平坦保护模式（与 svm.c 相同，对应 ACRN `protect_mode_init_vregs`）：CS 0x10、其余 0x18、CR0 = PE | ET | NE、
  RFLAGS 0x2、DR7 0x400、默认 PAT、分页关。
- VPID 未开：每次 VMX 切换都刷 guest 的线性映射。
- VMCS 页按 `[vm][vcpu]` 分配。`vm_destroy` 在 Service VM 的 pCPU 上执行，VMCS 可能仍在旧 pCPU 上“活动”（甚至是当前 VMCS）。
  `vm_set_affinity`（HSM-003）可以让重建的 post-launched VM 绑到别的 pCPU，这时新 pCPU 的 load 会对一个在别处活动的 VMCS 做
  VMCLEAR / VMPTRLD——SDM 说结果未定义（旧 pCPU 可能随后把缓存的 VMCS 数据写回内存）。
- 调度器（`sched_loop`）开头已有“VM 换了绑核，本 pCPU 上的 prev 是被销毁的旧化身，不保存、不恢复”的判断；暂停静默只对
  RUNNING / RUNNABLE / BLOCKED_IO 的 prev 调 `vcpu_arch_put`，BLOCKED 和 OFF 的不调。

## 决定

### D1 VPID：每个 vCPU 一个，与槽位静态绑定

- `vpid(v) = vmid × VCPUS_PER_VM + vcpu_idx`。vmid 非零、唯一（已有检查）且 `< 0x10000 / VCPUS_PER_VM`（新增检查）时，
  VPID 非零、全局唯一、不超过 16 位。与 SVM 的 ASID（= vmid）同一思路：不做分配器，不做代际号（ADR-0037 HV-045/AMD 修订）。
- ACRN（`create_vcpu`）也是每 vCPU 一个、从 VM 槽位算出；这里从 vmid 算，是为了让“标签唯一”的配置检查与 SVM 一致。
- 能力：`IA32_VMX_EPT_VPID_CAP` 有 INVVPID（bit 32）且有单上下文（bit 41）或全上下文（bit 42）类型，并且 secondary 控制允许
  “enable VPID”，才开 VPID；否则照旧不开（`x86: VMX on: ..., no VPID`）。类型选择写成纯函数 `vmx_invvpid_type`（host-test）。
- **INVVPID 在每次 `vcpu_arch_load` 执行**（ACRN 在每次首次 launch 时 `flush_vpid_global`），不在 destroy 里：
  INVVPID 只作用于执行它的逻辑处理器，而 destroy 在 Service VM 的 pCPU 上。旧化身在某个 pCPU 上留下的、带这个 VPID 的翻译，
  只可能被同一槽位的 vCPU 命中，而它在那个 pCPU 上第一次进入前必先经过 load。所以“回收后 INVVPID”落在“复用前、在复用的 pCPU 上”。
- INVEPT（单上下文）保留：它清的是这个 EP4TA 的 guest-physical 与 combined 映射，INVVPID 清的是这个 VPID 的 linear 与 combined 映射，
  两者互补。
- `start_ap` 的“同一 VM 的两个 vCPU 不能共用 pCPU”规则是为 SVM 的共享 ASID 定的；VMX 的 VPID 按 vCPU 分，不需要它，但规则在 common，
  保持不动，只改注释。

### D2 VMCS 按（vCPU，pCPU）各一页，不做跨 pCPU VMCLEAR

`vmcs_page[NR_VMS][VCPUS_PER_VM][NR_CPUS]`：load / resume 取当前 pCPU 那一页。一页 VMCS 只在它所属的 pCPU 上 VMPTRLD，
所以“在 A 上仍活动的 VMCS 被 B 使用”这种情况在结构上不存在：
- 旧化身的 VMCS 留在 A 上活动（甚至是 A 的当前 VMCS）无害，A 上的缓存写回也只写回它自己那页；
- 这个 vCPU 以后再绑到 A，A 上的 load 先 VMCLEAR 再 VMPTRLD，满足 SDM 的要求；
- `cur_vmcs[]` 始终等于硬件的当前 VMCS 指针（只有 load / resume 在本 pCPU 上改它，VMCLEAR 只在 load 里、紧跟着 VMPTRLD），
  所以交接说的“清 `cur_vmcs[]`”不再需要：它不会过时。

代价：`NR_VMS × VCPUS_PER_VM × NR_CPUS` 页（qemu_pc 3 个 VM、6 个 pCPU 是 36 页，144 KB）。标了 `shortcut:`：
核多到这个内存不合算，或 vCPU 可以迁移时，改成记录每个 VMCS 活动在哪个 pCPU，在那里经 IPI VMCLEAR（KVM `loaded_vmcs_clear`、Xen `vmx_clear_vmcs`）。

放弃的方案：
- **IPI 远程 VMCLEAR**（交接原文的做法，KVM / Xen 的做法）：需要“在指定 pCPU 上执行函数”的机制，现在没有；kick 的处理函数在
  `common/lapic.c`，要加一个厂商钩子（接缝变宽，SVM 写空实现）；新 pCPU 还要关中断等旧 pCPU 应答。约 40 行加接缝改动，换来的只是省几十页内存。
- **每次 put / block 都 VMCLEAR**：每次切换都变成 VMLAUNCH；而且暂停静默不对 BLOCKED / OFF 的 prev 调 put，被停（park）的 vCPU 的 VMCS 仍留在原地，
  不能覆盖所有路径。
- **销毁时 VMCLEAR**：destroy 在 Service VM 的 pCPU 上，碰不到别的 pCPU 上活动的 VMCS。

### D3 复位 / 销毁：只写内存，load 重建 VMCS

保持 H-276 的分工：
- `vcpu_arch_reset`（任意 pCPU）把 `struct vmx_vcpu` 清零再写 32 位平坦保护模式的初值，末尾 `x86_vcpu_reset`；
  另把这个 vCPU 的 virtual-APIC 页（H-279 的 TPR shadow，每 vCPU 一页，不是 VMCS 的一部分，可以普通写）清零。
  `irq_flush` 每次进入前都会从 vLAPIC 重写 VTPR，页里其余部分现在不用，所以这不是正确性修复，而是保证“上一个化身的东西
  一样不留”：以后开 APIC 寄存器虚拟化时，页里的其他寄存器就有意义了。`vcpu_arch_reset` 覆盖所有新起点（create、reset、SIPI），
  destroy 后必先 reset 才会再进入，所以 destroy 不再清一次；
- `vcpu_arch_destroy` 清零 `struct vmx_vcpu`，末尾 `x86_vcpu_destroy`；不碰 VMCS 页（活动 VMCS 的内存不能用普通写改）；
- 调度器随后的 `vcpu_arch_load` 在绑定的 pCPU 上 VMCLEAR（launch 状态清零）→ VMPTRLD → 写全部控制位、host 状态、段、
  `vmx_regs` 14 个字段，再 INVEPT、写 VPID 并 INVVPID。这就是“VMCS 回到初始状态”。

与 ACRN `init_vcpu_protect_mode_regs` 的差别：ACRN 在 guest 内存里放一张 GDT（`init_vgdt`）并让 GDTR 指向它；这里同 svm.c 一样
GDTR 为空（已有 ponytail 注释：Linux 和测试 guest 都先装自己的 GDT）。

### D4 接缝表里“留在后端”的三项：各写一份，不抽二级页表接缝

| 项 | SVM | VMX | 是否相同 |
|---|---|---|---|
| 不把 RAM 映射到 APIC 页上 | `vlapic_overlaps` / `vioapic_overlaps` | 同 | 检查相同；但 `vm_arch_mem_region` 里的同一检查归 H-278 |
| Service VM 的 io_req 页映射 | `npt_map(&npt_fmt_svm, &npt_pool, ..., NPT_RW \| NPT_NX)` | `npt_map(&ept_fmt, &ept_pool, ..., EPT_W \| EPT_WB)` | 形状相同，格式、页池、属性不同 |
| 标签唯一 | vmid = ASID，`< n_asids`，每 VM 一个 | vmid 派生每 vCPU 的 VPID，`< 0x10000 / VCPUS_PER_VM` | 形状相同，上界与含义不同 |

结论：不另抽二级页表接缝，三项各写一份。两份实现里真正相同的部分——表的遍历、拆分、回收——H-278 已经合成按 `struct npt_fmt`
参数化的 walker（数据形式的 Strategy），这就是二级页表的共用层。`vm_arch_create` 里剩下的是“用哪种格式、哪个池、什么属性”
加两三行检查；挪进 `arch/x86/common` 要么让 common 引 `svm/npt.h`（x86-vendor 边界规则禁止），要么在 `vendor.h` 加一个回调，
换几行重复不划算。

## 设计模式（GoF）检查

- 复用：XL-021 的 **Template Method** 式厂商接缝——通用生命周期（`vm_lifecycle.c`）定流程，后端只填 `vm_arch_*` / `vcpu_arch_*`；
  不新增接口。VPID 的静态绑定复用 SVM ASID 的同一决定（ADR-0037）。
- 采用：无新模式。VMCS 按 pCPU 分页是数据布局，不是新结构。
- 复用：H-278 的 **Strategy**（`struct npt_fmt`，数据形式）——二级页表的共用层已经在那里，本票不再加一层。
- 放弃：把 `vm_arch_create` 的检查与 io_req 映射抽成 common 的 **Template Method** 钩子——理由见 D4；
  VPID 分配器（**Object Pool** + 代际号）——静态绑定足够，触发条件同 SVM：VM 数超过标签数或 vCPU 可迁移。

## 与参照的差异

- ACRN：VPID 由 VM 槽位算出，每次首次 launch `flush_vpid_global`（全上下文）→ 这里由 vmid 算，单上下文 INVVPID（能用时）；
  ACRN 不处理 vCPU 换绑核后的 VMCS（每 vCPU 一页，`init_vmcs` 在新 pCPU 上直接 VMCLEAR）→ 这里每个 pCPU 一页。
- KVM：VPID 用位图分配、释放时 `vpid_sync_context`；VMCS 迁移时 IPI 旧 CPU `loaded_vmcs_clear` → 这里静态 VPID、按 pCPU 分页。
- Xen：VPID 用每 pCPU 的 ASID 代际（`hvm_asid_flush_vcpu`），换 pCPU 就换标签；`vmx_vmcs_reload` / `vmx_clear_vmcs` 经 IPI 清旧 pCPU →
  这里两者都不需要（vCPU 不迁移，换绑核只在 VM 重建时发生）。

## 时序

```mermaid
sequenceDiagram
    participant S as Service VM（pCPU0）
    participant L as vm_lifecycle.c
    participant X as vmx.c（S 的 pCPU）
    participant A as pCPU A（旧化身）
    participant B as pCPU B（新化身）
    S->>L: HC_VM_PAUSE / 轮询 QUERY 到 quiesced
    A-->>L: 安全点确认（VMCS A 页仍活动在 A 上）
    S->>L: HC_VM_DESTROY
    L->>X: vm_arch_destroy：拆 EPT、还根页
    L->>X: vcpu_arch_destroy：清 vmx_vcpu（不碰 VMCS 页）
    S->>L: HC_VM_CREATE
    L->>X: vm_arch_create：vmid 检查、x86_vm_boot_prepare、建 EPT
    L->>X: vcpu_arch_reset：vmx_vcpu 写初值
    S->>L: HC_VM_SET_AFFINITY（B）、HC_VM_START
    B->>B: vcpu_arch_load：VMCLEAR / VMPTRLD vmcs_page[vm][vcpu][B]
    B->>B: 写 VMCS、INVEPT、VMCS_VPID、INVVPID
    Note over A: vmcs_page[vm][vcpu][A] 只在 A 上用；再绑回 A 时由 A 的 load VMCLEAR
```

```mermaid
classDiagram
    direction LR
    class vm_lifecycle_c["common/vm/vm_lifecycle.c"]
    class vmx_c["vmx/vmx.c"] {
        vm_arch_create：vmid 范围与唯一、EPT
        vm_arch_destroy：拆 EPT
        vcpu_arch_reset / destroy：只写内存（vmx_vcpu、virtual-APIC 页）
        vcpu_arch_load：VMCS、INVEPT、VPID、INVVPID
        vmcs_page[vm][vcpu][pCPU]
    }
    class vmx_regs_c["vmx/vmx_regs.c"] {
        vmx_invvpid_type(cap)
    }
    class npt_c["svm/npt.c（通用 walker，ept_fmt，H-278）"]
    vm_lifecycle_c --> vmx_c : vm_arch_* / vcpu_arch_*
    vmx_c --> vmx_regs_c
    vmx_c --> npt_c
```

## 测试

- host-test `x86_vmx_test`：`vmx_invvpid_type` 的单上下文、只有全上下文、有类型位但没有 INVVPID、有 INVVPID 但没有可用类型、全无。
- QEMU：`make test-x86 X86=vmx` 加 `lifecycle` 场景（`tests/x86/expect/vmx-lifecycle.txt`，guest 与 SVM 的相同），
  期望 `x86: VMX on: EPT, unrestricted guest, TPR shadow, VPID`、VM0 `x1=0x0`、最后一个 VM1 化身 `x1=0x3`，不得出现 `vCPU parked`、`no EPT`。
  四个场景连续三次。`make test-x86`（svm）等全量 gate 不回退。
- 换绑核（D2）没有 QEMU 场景：x86 测试 profile 里能换绑核的只有 post-launched VM，要由 Service VM 映射它的 RAM、放进 guest 镜像、
  两次用不同的 `HC_VM_SET_AFFINITY` 启动；而且嵌套 KVM 在 L1 切换当前 VMCS 时就把 vmcs12 写回内存，共用一页 VMCS 的错误在这里
  多半也表现不出来（变异 `sharedvmcs` 存活，见“结果”）。

## 结果

最终提交在 develop cefa6ec 之上；QEMU 都在 flock 下跑，日志在 `hv-artifacts/h277/logs/`（rebase 前的在 `old/`、`rebase1/`）。

| gate | rc | 证据 |
|---|---|---|
| `make host-test` | 0 | 77 个 PASS 行，含 `x86_vmx PASS (75 assertions)` |
| `make` / `make dm` / `make -s dm-x86` | 0 / 0 / 0 | |
| `sg kvm -c 'make test-x86 X86=vmx'` ×3 连续 | 0 / 0 / 0 | 每次 7 个 PASS：boot、vmx、vmx-uart、vmx-mmio、vmx-npt、vmx-irq、vmx-lifecycle；日志行 `x86: VMX on: EPT, unrestricted guest, TPR shadow, VPID` |
| `make test-x86`（svm） | 0 | 9 个 PASS |
| `make test-x86-dm` | 0 | `x86 DM PASS` |
| `make test-x86-linux` | 2，重跑 0 | 第一次：DM 启动的 VM2（SVM、TCG）在 trace 阶段 `ENTRY_TRAMPOLINE stack guard page was hit` 后 panic（`x86-linux-gate-fail1.log`）；本分支的 SVM 镜像与 develop 只差 `vintr.c` 一行注释，视为偶发，原样重跑一次 `x86 Linux PASS` |
| `make test` | 0 | `ALL PASS`；唯一的 `service reported quiescence FAIL` 是预期的反例 |
| `make test-linux` | 0 | `Linux XVM PASS` |

lifecycle 场景的关键行：VM0 `x1=0x0`（复位、20 次建-跑-毁、300 次建-毁全部成功，EPT 池不漏），最后一个 VM1 化身跑完三轮 `x1=0x1/0x2/0x3`。
rebase 到 H-278 之后 `vmx-npt`（EPT 编辑）在 VPID 打开时也是绿的：单上下文 INVEPT 清 combined 映射，不分 VPID。

变异（各做一次，确认结果后还原，`cmp` 干净；QEMU 变异只跑 lifecycle 场景）：

| 变异 | 结果 |
|---|---|
| `vmx_invvpid_type` 不看 bit 32 | `x86_vmx` FAIL |
| `vmx_invvpid_type` 先选全上下文 | `x86_vmx` FAIL |
| 不请求 VPID 控制位（`novpid`） | lifecycle FAIL：`..., no VPID`，expect 行缺失 |
| VMCS 的 VPID 写 0（`vpid0`） | lifecycle FAIL：`VMLAUNCH failed, error 7`（无效控制字段）——说明 VPID 确实生效 |
| 去掉 load 里的 INVVPID（`noinvvpid`） | **存活**：嵌套 KVM 上测不出（见已知缺口） |
| VMCS 不按 pCPU 分页、全用第 0 页（`sharedvmcs`，只在 2a6fa43 上跑过） | **存活**：lifecycle 不换绑核（见“测试”） |

novpid、vpid0、noinvvpid 在 2a6fa43 与 cefa6ec 上各跑过一次，结果相同。

## 已知缺口

- D2 的换绑核路径没有 gate 覆盖（见“测试”）；论证靠“一页 VMCS 只在一个 pCPU 上用”的构造。
- INVVPID 是否必要在嵌套 KVM 上测不出来：KVM 对 L2 的 VPID 自行管理，L1 的 VPID 变化或漏刷不一定表现出来；真机 VMX 未验证。
- guest 的 DR6、DR0–3 不在 VMCS 里，VMX 不切换；SVM 也只切 DR6 / DR7。复位不清它们，留给有调试寄存器需求的 guest（H-280 之后）。
- VPID 静态绑定，没有分配器：VM 数超过 `0x10000 / VCPUS_PER_VM` 或 vCPU 可迁移时再做（同 SVM ASID）。
- `vm_arch_create` 新增的 vmid 上界检查没有测试：建 VM 的路径不在 host-test 里，测试 profile 的 vmid 都很小。
- x86 Linux gate 出现过一次 VM2 在 SVM / TCG 上的 panic（见“结果”），未查根因；与本票代码无关，但若再现应单独开票。
