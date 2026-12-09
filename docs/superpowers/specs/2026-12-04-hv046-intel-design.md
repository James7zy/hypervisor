# HV-046/Intel：EPT 编辑（mem_region、gpa2hpa、ENOMEM 回滚、内存类型、INVEPT）

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。约 1 小时 10 分钟完成，在时间盒内。
**Linear**：H-278（HV-046/Intel）；AMD 对应 H-254（HV-046/AMD）。
**时间盒**：6 小时（2026-12-04 07:46 开工），范围锁定在下面的“目标”；到期即止，剩余列入“已知缺口”。
**架构覆盖**：Intel（`hypervisor/arch/x86/vmx/`）。AMD：`svm/npt.c` 的 walker 改成按表项格式参数化，NPT 的表项一位不变；arm64 不改。
**ABI**：不变（`HC_VM_MEM_REGION` / `HC_VM_GPA2HPA`、`VM_MEM_*` 都是现成的）。
**风险**：R3（二级地址翻译、TLB、VM 间隔离）。

## 目标

- `vm_arch_mem_region` / `vm_arch_gpa2hpa` 在 EPT 上实现，语义与 NPT 版相同（[钩子契约表](../../reference/arch-hook-contract.md)）：
  map / unmap / protect 4 KB 粒度，2 MB 叶子按需拆分，ENOMEM 全有或全无，APIC 页重叠拒绝。
- 内存类型：RAM WB，设备 UC（EPT memory type 字段 + ignore-PAT 位），WC 照 `VM_MEM_WC`。
- 改映射后 INVEPT（单上下文），覆盖所有可能缓存它的 pCPU；EPT violation 走 `x86_exit_*` 的 MMIO 路径（H-276 已接好，本票不动）。
- 去掉 H-276 的 shortcut：EPT 不再是“NPT 表项读成 EPT”（UC、X 恒开），由真正的 EPT 叶子格式建。
- host-test 覆盖 EPT 表项格式、拆分、回滚；`make test-x86 X86=vmx` 加跑 `npt` 场景。

不在范围：VPID、EPT A/D 位、1 GB 叶子、#VE、MTRR 虚拟化（guest 看不到 MTRR，Linux 按 UC 处理，见“已知缺口”）、arm64 `s2_table.c` 与本 walker 合并。

## 现状（读代码核实）

- `svm/npt.c`：x86 四级表的 walker（map_leaf、split_at、prepare、reclaim_path、leaf_cover、lookup、teardown），
  表项格式写死：叶子 = `hpa | P | U | attr | PS`，`ATTR_BITS = RW | PWT | PCD | NX`，`attr_ok` 只认 PAT 索引 0 / 1 / 3。
- `vmx/vmx.c`：`vm_arch_create` 用 `npt_map(..., NPT_RW)` 建 EPT，叶子读成 EPT 是 R W X、内存类型 0（UC）；
  `vm_arch_mem_region` 返回 `VM_MEM_EINVAL`；`gpa2hpa` 已经用 `npt_lookup`。INVEPT 只在 `vcpu_arch_load` 做。
- NPT 与 EPT 的表项只差三处：
  | | NPT（AMD APM 5.3） | EPT（SDM 3C “EPT Translation Mechanism”） |
  |---|---|---|
  | 位 0 | P | R |
  | 表项（非叶） | `P RW U` = 0x7 | `R W X` = 0x7 |
  | 叶子恒置位 | P、U（位 2） | R（位 2 是 X，不能恒置） |
  | 写 | RW（位 1） | W（位 1） |
  | 执行 | NX（位 63）关 | X（位 2）开 |
  | 内存类型 | PWT / PCD 选 host PAT 项 | 位 5:3 类型 + 位 6 IPAT |
  | 位 7 | PS（PTE 中是 PAT） | PS（PTE 中忽略） |

  本代码建的 EPT 表项都带 R（`VM_MEM_R` 是必需位），所以“位 0 = 存在”、“位 7 = 大页”、表项 0x7、地址位这些 walker 的判断两种格式都成立。

## 决定

### D1 一个 walker，表项格式是数据（Strategy）

`struct npt_fmt { leaf, attrs, w, x, nx, type_mask, type[3] }`（`svm/npt.h`）：
- `leaf`：每个叶子恒置的位（NPT `P | U`，EPT `R`）；`attrs`：`npt_protect` 改写、拆分时保留的位；
- `w` / `x` / `nx`：`VM_MEM_W` / `VM_MEM_X` 对应的位（NPT 用 NX 表示“不可执行”，EPT 用 X 表示“可执行”）；
- `type[WB, DEVICE, WC]` 与 `type_mask`：内存类型字段，也是 `attr_ok` 唯一接受的三个值。

`npt_map` / `npt_unmap` / `npt_protect` / `npt_attr_from_prot` 多一个 `const struct npt_fmt *` 参数；`npt_lookup`、`npt_teardown`
与格式无关，不变。`npt_fmt_svm` 在 `svm/npt.c`，`ept_fmt` 在新文件 `vmx/ept.c`（头文件 `vmx/ept.h` 给出 `EPT_W / X / UC / WC / WB / IPAT`）。
walker 留在 `svm/npt.c`，不搬目录（搬到 `common/` 只是改名，三个并行切片都在动 x86 Makefile，留给下一次真正需要时）。

`npt_attr_from_prot` 也因此只有一份：`R` 必需、未知位与类型 3 拒绝、设备恒不可执行，两种格式规则相同。

### D2 EPT 叶子

| `VM_MEM_*` | EPT 位 | 说明 |
|---|---|---|
| R | R（格式恒置） | |
| W | W | |
| X（非设备） | X | 设备恒无 X（同 NPT、arm64） |
| WB | 类型 6，IPAT 0 | 与 guest PAT 组合（guest 选 UC- 时为 UC，与 NPT 上 host WB + guest PAT 一致） |
| DEVICE | 类型 0，IPAT 1 | IPAT 0 时 EPT UC 与 guest PAT 按 MTRR 规则组合，guest PAT 的 WC 会把设备变 WC；NPT 上 host UC 优先，IPAT 让 EPT 得到同样语义 |
| WC | 类型 1，IPAT 0 | |

`vm_arch_create`：静态 VM 的 RAM `W | X | WB`，Service VM 的 io_req 页 `W | WB`（无 X，同 NPT 的 NX）。

### D3 INVEPT：每个 vCPU 进入前在自己的 pCPU 上做

INVEPT 只作用于执行它的逻辑处理器。`vm_arch_mem_region` 在 Service VM 的 pCPU 上执行，目标 VM 已暂停并 quiesced（或 CREATED），
所以改表之后给目标每个 vCPU 置 `ept_stale`，`vcpu_arch_run` 进入前在 vCPU 绑定的 pCPU 上检查：置位就清零并 `invept(eptp)`（单上下文，
不支持时全部上下文）。这正是 svm.c 给每个 VMCB 置 `TLB_CONTROL`、下次 VMRUN 生效的同构做法。

为什么只需这些 pCPU：vCPU 固定在一个 pCPU 上；某个 EPTP 在 pCPU 上第一次使用之前，必经 `vcpu_arch_load` 的 INVEPT（根页可能被复用）。
所以“自上次 INVEPT 后用过这个 EPTP 的 pCPU”只有目标各 vCPU 绑定的那些。失败也要置位：`ENOMEM` 前可能已经拆过 2 MB 叶子，
翻译没变但 2 MB 的 TLB 项按旧粒度缓存（与 NPT 相同的规则）。

与参照：ACRN `ept_flush_guest` 给每个 vCPU 发 `ACRN_REQUEST_EPT_FLUSH`，下次进入前 `invept`——形状相同；KVM 用
`kvm_flush_remote_tlbs` 发 IPI 把运行中的 vCPU 踢出去。这里目标一定没在运行，不需要 IPI。

### D4 `vm_arch_mem_region` 是 svm.c 的同构版本

参数检查、APIC / IOAPIC 页重叠拒绝、锁（`ept_lock`）、返回码映射（ENOMEM → `VM_MEM_EBUSY`，其他 → `VM_MEM_EINVAL`）逐行对照 svm.c。
函数留在 `vmx.c`（它要用 `ept_pool` / `ept_lock` / `vmxv`，这些都是 vmx.c 的私有状态；挪到 `ept.c` 要把它们导出，并与 H-277 改
`vm_arch_create` / `destroy` 冲突更大）。`ept.c` 只放 EPT 自己的东西：表项格式。

### D5 gate：`npt` 场景在 VMX 上跑

`npt0`（Service VM）对 VM1 的 EPT 做 protect（拆 2 MB）、unmap + map（换页）、RAM 外 map / 查 / unmap，恢复 VM1；VM1 写只读页 P
触发 EPT violation（有表项，不是 MMIO），vCPU 停下；`npt0` 再把 P 改回可写、复位、启动 VM1，VM1 读写 P、在 F 读到 MAGIC。
`tests/x86/expect/vmx-npt.txt` 与 `npt.txt` 一一对应，只有违例那一行换成 VMX 的格式（`VMX EPT: ... qual=`）。

### D6 GoF 检查

- 采用：**Strategy**（数据形式）——`struct npt_fmt` 是表项格式的策略对象，walker（固定算法）不知道自己在建哪种表。
  选数据而不是函数指针：两种格式的差别都是“哪些位”，没有行为差异，数据就够了，也让 `npt_attr_from_prot` 合成一份。
- 复用：XL-021 的 **Template Method** 式厂商接缝（`vm_arch_*` 钩子、`x86_exit_*`）；svm.c 的 `TLB_CONTROL` 延迟刷新形状。
- 放弃：
  - **Template Method**（walker 骨架 + 每格式重写 `make_leaf` / `attr_ok` 等钩子函数）：C 里就是函数指针表，ACRN `pgtable.c` 的
    `struct pgtable` 那样；这里差异只有位，函数指针是多余的间接层。
  - **两份拷贝**（`ept.c` 复制 `npt.c`）：npt.c 的 ponytail 注释本来就要求“第一次两边都要修时合并”，复制只会把 314 行变成 628 行。
  - 编译期模板（`#define` 后 `#include "npt.c"`）：host-test 要在同一个进程里测两种格式时不可行，可读性也差。

## 与参照的差异

- ACRN `guest/ept.c` + `pagetable.c`：编辑后 `ept_flush_guest` 给每个 vCPU 发 `ACRN_REQUEST_EPT_FLUSH`，进入前 `invept`，与 D3 同形；`struct pgtable` 带 `default_access_right`、`pgentry_present`、`clflush_pagewalk` 等函数指针，
  同一套 `mmu_add` / `mmu_modify_or_del` 建 host 页表与 EPT。这里同样一个 walker，但格式是纯数据；ACRN 的 2 MB / 1 GB 拆分与这里
  一致；ACRN 没有 ENOMEM 回滚（`alloc_page` 池空时 debug 版 ASSERT，release 版给 EPT 一个共享的 dummy page 顶上）。ACRN 的设备映射 `EPT_UNCACHED` 不设 IPAT，这里设（D2）。
- KVM：EPT 的内存类型由 `vmx_get_mt_mask` 按“有无非一致性 DMA”决定，普通 RAM 给 WB + IPAT；这里 RAM 不设 IPAT，让 guest PAT 起作用，
  与 NPT 上 guest PAT 与 host PAT 组合的语义一致（同一个 `VM_MEM_WB` 在两种后端上意义相同）。
- Xen `p2m-ept.c`：`ept_set_entry` 在 2 MB 叶子里改一页时同样先拆分（`ept_split_super_page`），失败回退；Xen 用 `ept_sync_domain`
  对 domain 的 dirty cpumask 发 IPI，这里目标已暂停，用“下次进入前”代替。

## 时序

```mermaid
sequenceDiagram
    participant S as Service VM（npt0）
    participant H as hypercall.c
    participant V as vmx.c vm_arch_mem_region
    participant W as svm/npt.c（walker）
    participant F as vmx/ept.c ept_fmt
    participant T as 目标 vCPU 的 pCPU
    S->>H: HC_VM_PAUSE，等 quiesced
    S->>H: HC_VM_MEM_REGION(PROTECT P, R)
    H->>V: vm_arch_mem_region
    V->>F: npt_attr_from_prot(&ept_fmt) → 0x30
    V->>W: npt_protect(&ept_fmt, ...)（ept_lock）
    W->>W: 拆 2 MB 叶子（保留 leaf | attrs），改 P 的属性
    W-->>V: rc、flush
    V->>V: flush → 每个 vCPU ept_stale = true
    S->>H: HC_VM_RESUME
    T->>T: vcpu_arch_run：ept_stale → INVEPT(eptp)，进入
    T->>T: guest 写 P → EPT violation（有表项）→ 打印并停 vCPU
```

```mermaid
classDiagram
    direction LR
    class npt_fmt["struct npt_fmt（svm/npt.h）"] {
        leaf, attrs
        w, x, nx
        type_mask, type[3]
    }
    class npt_c["svm/npt.c（walker）"] {
        npt_fmt_svm
        npt_attr_from_prot(f, prot)
        npt_map / unmap / protect(f, ...)
        npt_lookup / npt_teardown
    }
    class ept_c["vmx/ept.c"] {
        ept_fmt
    }
    class svm_c["svm/svm.c"] {
        vm_arch_create / mem_region / gpa2hpa
        TLB_CONTROL 延迟刷新
    }
    class vmx_c["vmx/vmx.c"] {
        vm_arch_create / mem_region / gpa2hpa
        ept_stale → vcpu_arch_run 的 INVEPT
    }
    npt_c ..> npt_fmt : 按格式建叶子
    ept_c ..|> npt_fmt
    npt_c ..|> npt_fmt : npt_fmt_svm
    svm_c --> npt_c : &npt_fmt_svm
    vmx_c --> npt_c : &ept_fmt
    vmx_c --> ept_c
```

## 测试

- host-test `ept_test`（新，npt.c + ept.c + pgpool.c 同源编译）：`VM_MEM_*` → EPT 位（RWX WB、只读、设备 UC + IPAT 无 X、WC）；
  4 KB / 2 MB 叶子与表项的位；拒绝（UC 不带 IPAT、WB 带 IPAT、保留类型 2 / 7、调用方给 R / PS / 位 63），拒绝不占页；
  protect 拆分（PS 去掉、只改目标页、同属性不刷新、改成设备）；拆分保留类型、IPAT、X；拆分 ENOMEM 不变且不刷新；map 中途
  ENOMEM 全部撤回；unmap 拆分与空表回收；teardown。
- host-test `npt_test`：调用改为传 `&npt_fmt_svm`，断言不变（NPT 表项一位不变的证据）。
- QEMU：`make test-x86 X86=vmx` 四个场景（basic、uart、mmio、npt）三次；`make test-x86`（svm）9 PASS 与其余全量 gate 不回退。

## 结果

全部在本分支（base develop 12b6f5a）上跑，QEMU 都在 flock 下，日志在 `hv-artifacts/h278/logs/`。

| gate | rc | 证据 |
|---|---|---|
| `make host-test` | 0 | 77 个 PASS 行，含 `ept PASS (57 assertions)`、`npt PASS (96 assertions)`（断言数与改前相同）、`x86_vmx PASS (46 assertions)` |
| `make` / `make dm` / `make -s dm-x86` | 0 / 0 / 0 | |
| `make test` | 0 | `ALL PASS`；唯一的 `service reported quiescence FAIL` 是预期的反例 |
| `make test-linux` | 0 | `Linux XVM PASS` |
| `make test-x86`（svm） | 0 | 9 个 PASS（boot、svm、lifecycle、npt、uart、mmio、irq、pt、pt-absent） |
| `make test-x86-linux` | 0 | `x86 Linux PASS` |
| `make test-x86-dm` | 0 | `x86 DM PASS` |
| `sg kvm -c 'make test-x86 X86=vmx'` ×3 连续 | 0 / 0 / 0 | 每次 5 个 PASS：boot、vmx、vmx-uart、vmx-mmio、vmx-npt |

npt 场景的关键行：`[hv] VMX EPT: VM1 gpa=0x1100000 qual=0x18a`——写（位 1）、该页可读不可写不可执行（位 3:5 = R）、线性地址有效（位 7）、
最终翻译（位 8），即 protect 拆出的只读页生效、走的是“有表项”的停 vCPU 分支而不是 MMIO；随后 `done VM0 (x1=0x0)`（npt0 的
11 个失败位全为 0：拆分后邻页不动、换页、RAM 外映射与撤销、gpa2hpa 都对）、`done VM1 (x1=0x2)`（复位后读写 P、在 F 读到 MAGIC）。

变异（各做一次，确认结果后还原，`cmp` 干净）：

| 变异 | 结果 |
|---|---|
| `ept_fmt` 的设备类型去掉 IPAT | `ept_test` 崩溃（rc 139） |
| `ept_fmt.leaf = 0`（叶子不带 R） | `ept_test` 崩溃（rc 139） |
| `ept_fmt.x = 0`（X 从不置位） | `ept_test` FAIL |
| `split_at` 保留位只取 `f->attrs`（丢掉 R / P U） | `ept_test`、`npt_test` 都 FAIL |
| `split_at` 保留位写死 NPT 的 `P | U` | 存活：对 EPT 是等价变异（位 2 本来就在 `attrs` 里，掩码不会添位） |
| `attr_ok` 多接受类型 0（UC 不带 IPAT） | `ept_test` FAIL |
| `map_leaf` 写死位 2（EPT 叶子恒有 X） | `ept_test` FAIL（第一版测试存活，补上“无 X 的 2 MB 叶子”用例后 FAIL） |
| `npt_attr_from_prot` 设备也可执行 | 两个测试都 FAIL |
| `npt_protect` 不清旧属性位 | 两个测试都 FAIL |
| 去掉 `vcpu_arch_run` 的 INVEPT | **存活**：嵌套 KVM 上 `vmx-npt` 仍 PASS。L0 写保护 L1 的 EPT 页、改表时同步影子 EPT，L1 漏掉 INVEPT 看不出来；只能靠真机验证 |

## 已知缺口

- MTRR：CPUID 不报 MTRR，Linux guest 把 WB 的 io_req 页映射成 UC-，EPT WB 与 guest UC 组合仍是 UC（与 NPT 的 ponytail 相同）。
- 没有 VPID：每次 VMX 切换刷新 guest 的线性映射（H-276 已记）。
- 只在嵌套 KVM 上验证：嵌套 KVM 的 L0 自己决定 L2 内存类型（`vmx_get_mt_mask` 不看 L1 EPT 的类型位），所以 gate 看不到
  内存类型与 IPAT 的效果，只有 host-test 验证位的写法；L0 同步影子 EPT，也看不出漏掉的 INVEPT（见变异表）。两者真机待验。
- arm64 `s2_table.c` 与本 walker 没有合并（npt.c 的 ponytail 改为“第一次两边都要修时合并”）。
