# HV-046/AMD：NPT 编辑 —— 设计

> 日期：2026-12-02。Linear [H-254](https://linear.app/jamestam/issue/H-254)（父票 HV-046，批次 AMD-Core）。
> 前置：HV-045/AMD（NPT 来自页池）。对应 ARM：HV-046/ARM（`s2_table.c` 的 ENOMEM 回滚、块拆分、运行期 PROTECT）。
> 时间盒：≤ 1 天。风险等级 **R3**（二级页表、VM 隔离、TLB）。

## 目标

`vm_arch_mem_region` / `vm_arch_gpa2hpa` 在 NPT 上实现，语义与 ARM 一致，Service VM 的 `HC_VM_MEM_REGION` /
`HC_VM_GPA2HPA` 在 x86 上可用。

## 现状与调用方

- 通用层 `hc_vm_mem_region`：目标必须已暂停且静默；MAP 逐个 4 KB 页调 arch（源页经调用者自己的 `vm_arch_gpa2hpa` 翻译），
  失败时由通用层撤销已映射的前缀；UNMAP / PROTECT 整段调一次 arch。`hc_vm_gpa2hpa` 可在目标运行时调用。
- ARM：`stage2_region_op` 持表锁调 `s2_map / s2_unmap / s2_protect`，有改动就做 VMID 级 TLBI。
- x86：两个钩子还在 `stub/hooks.c`（返回 EINVAL）；静态 RAM 由 `npt_map_2m` 映射成 2 MB 页；NPF 退出直接停 vCPU。

## 范围决定（架构师裁定，记入 H-254 与 ADR-0025 / ADR-0034 的 HV-046/AMD 修订）

1. **只做到 2 MB 页**（票面已排除更大的页）。PDPT 一级只有表项；遇到 1 GB 叶子（不会由本代码产生）一律 EINVAL。
2. **NPF 不交给 MMIO 分发**：没有指令解码（HV-053，H-255 已写明“MMIO（NPF）退出解码与分发”）就无法仿真，交过去也只能失败。本票的 NPF 处理是打印
   `gpa` 与错误码后停这个 vCPU（同 ARM 的“没有 MMIO 处理者的数据中止”）；转交 MMIO 分发随 HV-053 一起做。
3. **内存类型**：NPT 叶子的 PWT / PCD 选 host PAT 的 0–3 项：WB → 0，DEVICE → 3（UC），WC → 1。`x86_virt_cpu_init`
   整体写入 host PAT（复位值，只把第 1 项改成 WC；整写才不依赖加载器留下的值；host 自己的页表只用第 0 项，`head.S` 的 `0x83`）。PAT 位（PTE 第 7 位、PDE 第 12 位）
   不用。TCG 不模拟内存类型，正确性靠 host-test 的编码断言与审查。
4. **NX**：NPT 的 NX 位（第 63 位）要 host `EFER.NXE` = 1，`x86_virt_cpu_init` 在每个 pCPU 上置上（host 页表不用第 63 位，
   无副作用）；CPU 不支持 NX（CPUID 8000_0001 EDX 第 20 位）就与“没有 SVM”一样停机。PAT 写入同样每个 pCPU 都做。
5. **TLB**：编辑时目标 VM 已暂停，没有 vCPU 在跑。有改动（`*flush`，**含失败路径**：拆分成功后另一端 ENOMEM）就给该 VM
   每个已有 VMCB 的 vCPU 置 `TLB_CONTROL`（FlushByAsid = CPUID 8000_000A EDX 第 6 位，有则 3 = 只刷本 ASID，否则
   1 = 全刷），`vcpu_arch_run` 在 VMRUN 后清 0。没 reset 过的 vCPU 没有 VMCB（`vcpu[1]` 在 x86 上从未 reset），跳过——
   它 reset / load 时本来就置 1。vCPU 绑核，下次 VMRUN 就在留有旧翻译的那个 pCPU 上。
6. **映射登记**（票面目标里的 `vm_memmap`）：不接，与 ARM 相同；通用层的 MAP 逐页翻译 + 前缀回滚已经满足“失败回滚”。

## 设计

`svm/npt.c` 改成与 `s2_table.c` 同形的一组纯函数（host 可测），格式换成 x86 的 4 级表：

| 函数 | 语义（与 ARM 相同的部分不重复） |
|---|---|
| `npt_attr_from_prot(prot)` | `VM_MEM_*` → 叶子属性位（RW、PWT/PCD、NX）；没有 R 或类型未知 → `NPT_ATTR_INVALID` |
| `npt_map(pool, root, gpa, hpa, len, attr, *flush)` | 4 KB 对齐；能用 2 MB 就用 2 MB；路上有已映射的项 → EINVAL；**全有或全无**：失败时撤销本次的叶子并回收本次新建、仍为空的表。2026-12-28 补：回收过已挂上的表就置 `*flush`，以前漏了（[参考映射测试](2026-12-28-stage2-model.md)的 D2） |
| `npt_unmap(pool, root, gpa, len, *flush)` | 整段必须已映射；起止落在 2 MB 叶子中间就先拆分（池不够 → ENOMEM，翻译不变）；变空的 PT / PD / PDPT 还回池 |
| `npt_protect(pool, root, gpa, len, attr, *flush)` | 同 unmap 的整段与拆分规则；只改属性位，输出地址不变 |
| `npt_lookup(root, gpa, *hpa)` | 软件遍历，带页内偏移 |
| `npt_teardown(pool, root)` | 不变 |

- 叶子：`hpa | P | U | attr`，2 MB 再加 PS；表项：`pa | P | RW | U`（每级 U = 1，嵌套遍历按用户访问算）。
- 拆分：2 MB 叶子 → 512 个 4 KB 叶子，属性照抄，去掉 PS（PTE 的第 7 位是 PAT）。
- `npt_map_2m` 删去，静态 RAM 改用 `npt_map(..., WB | RW | X)`。

`svm.c`：

- `vm_arch_mem_region`：UNMAP 不带属性（prot 为 0，不经 `npt_attr_from_prot`，后者拒绝缺 R）；MAP / PROTECT 经
  `npt_attr_from_prot`（DEVICE 恒 NX）→ 持 `npt_lock` 读根、调 map / unmap / protect → 有改动就置各 vCPU 的
  `TLB_CONTROL`；ENOMEM → `VM_MEM_EBUSY`，其余失败 → `VM_MEM_EINVAL`。通用层只给 MAP 查对齐，UNMAP / PROTECT 的
  对齐、零长、回绕与 48 位 GPA 上限由 `npt.c` 自己查。
- `vm_arch_gpa2hpa`：持 `npt_lock` 读根并调 `npt_lookup`；根为 0（EMPTY 槽）→ EINVAL（x86 恒等映射下地址 0 可读，
  不能靠缺页兜底）。
- **根的读写都在 `npt_lock` 里**：create 在锁内装上根，destroy 在锁内拆表并清 0。`hc_vm_gpa2hpa` 不持生命周期锁，
  另一 pCPU 上的查询可能与 destroy 并发；锁外清根会让查询走已释放、甚至被下一次 create 重用的页。
- NPF：`[hv] SVM NPF: VM%u gpa=0x%lx info=0x%lx rip=0x%lx vcpu=%u: vCPU parked`，然后停 vCPU。

```mermaid
sequenceDiagram
    participant S as Service VM（VM0）
    participant H as hypercall.c（通用）
    participant A as svm.c
    participant N as npt.c
    S->>H: HC_VM_PAUSE(1)，轮询到 quiesced
    S->>H: HC_VM_MEM_REGION(1, PROTECT, P, 4 KB, R)
    H->>A: vm_arch_mem_region
    A->>N: npt_protect：拆分 P 所在的 2 MB 叶子，P 去掉 RW
    A->>A: 各 vCPU 的 VMCB.TLB_CONTROL = 3（有 FlushByAsid）或 1
    S->>H: HC_VM_RESUME(1)
    Note over A: VM1 写 P → #VMEXIT(NPF) → 打印、停 vCPU
```

```mermaid
flowchart LR
    HC["common/hypercall/hypercall.c"] -->|vm_arch_mem_region / gpa2hpa| SVM["svm/svm.c"]
    SVM -->|npt_map / unmap / protect / lookup| NPT["svm/npt.c"]
    NPT --> POOL["common/mm/pgpool.c"]
    HT["tests/host/npt_test.c"] --> NPT
```

## 设计模式检查（GoF）

- 候选：把 `s2_table.c` 的遍历 / 拆分 / 回滚抽成通用骨架，格式差异（级数、叶子判定、属性位）放进一组函数指针
  （Template Method / Strategy，即 ACRN `pgtable.c` 的 `struct pgtable` 做法）。级数与叶子判定正是 ops 表能参数化的，
  技术上可行。**本票不做，理由只在范围与风险**：那是对 ARM 已验收的 Stage-2 代码的重构（R3，要重跑整套 ARM 门禁），
  放进 ≤ 1 天的 AMD 切片违反范围锁。
- 记为债务：`npt.c` 文件头的 `ponytail:` 写明它是 `s2_table.c` 的孪生、两者逐函数同形，以便日后机械合并。
  触发条件：Intel EPT 落地，或第一次需要在两个遍历器里同时修同一个问题，先到者为准。
- 复用：通用页池、通用 hypercall 层的暂停检查与 MAP 逐页翻译 / 回滚、ARM 的错误码语义。

## 测试

- **host-test `npt_test`**（扩充 HV-045/AMD 已有的文件，与 `s2_test` 同形）：
  - 编码：WB / DEVICE / WC、RO、NX 的叶子位逐位断言；`npt_attr_from_prot` 拒绝无 R、未知类型、未知位；
  - map：2 MB 与 4 KB 的选择、已映射拒绝、越界拒绝；池耗尽时全有或全无（池计数回到调用前）；
  - unmap / protect：拆分 2 MB 叶子后邻页翻译与属性不变；部分未映射 → EINVAL 且不变；拆分时池耗尽 → ENOMEM 且翻译不变；
    一端拆分成功、另一端 ENOMEM 时 `*flush` 已置；unmap 后变空的表还回池；
  - lookup：带偏移、未映射 → EINVAL；1 GB 叶子拒绝。
- **场景 `npt`**（`make test-x86` 第三次 QEMU 运行；VM0 装 `npt0`，VM1 装 `npt1`；VM1 的 RAM 是 GPA 16 MB → HPA
  0x40200000 的一个 2 MB 页，P = 0x1100000、F = 0x1102000 都在里面，所以每次编辑都要拆分）：
  1. VM0 在自己的页 M（0x1180000）写入 MAGIC；HLT（VM1 入队，必让出）；VM1 第一次启动：RAM 里的计数器 `BOOTS` 记 1，
     在 F 读不到 MAGIC 就 HLT 让出（握手，不靠时序）；
  2. VM0 停 VM1（暂停、有界轮询到 quiesced）；`GPA2HPA(1, P)` = 0x40300000；`PROTECT(1, P, 4 KB, R)`；P、P + 4 KB、
     栈页的翻译不变；`UNMAP(1, F)`、`MAP(1, F ← M, R | W)`、`GPA2HPA(1, F)` = M；RAM 外的 0x8000000：MAP、翻译带偏移、
     UNMAP、之后查询失败；
  3. RESUME，HLT：VM1 在 F 读到 MAGIC，写 P → NPF → `[hv] SVM NPF: VM1 gpa=0x1100000 info=0x100000007`（P、W、U
     与“最终翻译”位：是权限错误，不是缺页）→ 停；
  4. VM0 有界轮询到 VM1 没有在线 vCPU；停 VM1；`PROTECT(1, P, R | W)`；RESET；START；报告失败位；
  5. VM1 第二次启动（`BOOTS` = 2，复位不清内存）：写 P 并读回，在 F 读到 MAGIC，报告 `x1=0x2`。
  - 期望文件 `npt.txt`：上面的 NPF 行、`done VM0 (x1=0x0)`、`done VM1 (x1=0x2)`；禁止 `SVM exit 0x`（别的停机）、
    `(x1=0xf1)`（写只读页竟然成功）、`no nested page table`。
- **变异**（均使场景失败）：
  - PROTECT 什么都不做、或属性忽略 W → VM1 写 P 成功，报 `0xf1`，VM0 轮询超时 `0x80`；
  - 拆分不抄属性 → 邻页变只读，NPF 落在别的 GPA；
  - NPF 不停 vCPU → 同一条指令反复 NPF，VM0 轮询超时 `0x80`；
  - protect 不置 `TLB_CONTROL` → TCG 看不到（VMRUN / #VMEXIT 都重载 CR3、整体刷新），记真机缺口。

## 已知限制

- TCG 不模拟内存类型与 ASID 标记的 TLB：WC / UC 与 `TLB_CONTROL` = 3 只由编码断言与审查保证，需要 AMD 真机。
- NPF 不做 MMIO 仿真（范围决定 2）。
- 没有 1 GB 页。

## 关卡①（2026-12-02，R3，approve with changes，2 major / 6 minor / 1 nit；全部处理）

1. （major）`gpa2hpa` 与 destroy 的竞争：destroy 在锁外清根 → 根的读写都移进 `npt_lock`（见“设计”）。
2. （major）决定没记在下一位读者会看的地方 → ADR-0025 与 ADR-0034 的 HV-046/AMD 修订、钩子契约表（`cpu_arch_init`、
   `vcpu_arch_run`、两个编辑钩子）、H-254 评论（决定 2 指向 H-255）、`svm.c` 里过时的 `ponytail:` 与 NPF 注释。
3. （minor）失败路径也要刷 → 范围决定 5 写明；host-test 断言“一端拆分后 ENOMEM”时 `*flush` 已置。
4. （minor）没有 VMCB 的 vCPU 要跳过（否则写到物理地址 0x5C）→ 写明（代码已跳过）。
5. （minor）UNMAP 不经属性转换、DEVICE 恒 NX、UNMAP / PROTECT 自查范围 → 写明。
6. （minor）NXE 与 PAT 每个 pCPU 都写；置 NXE 前查 NX 支持 → 加入启动检查；FlushByAsid 的 CPUID 位写明。
7. （minor）场景与变异描述过时 → 按实际 guest 重写（握手页 F、BOOTS 计数器、期望行），更正“NPF 不停 vCPU”变异的检测点。
8. （minor）GoF 理由只该是范围与风险 → 改写；`npt.c` 记 `ponytail:` 孪生债务，触发条件提前到“第一次两边同修”。
9. （nit）映射登记不接（范围决定 6）；host-test 是扩充已有文件。

## 关卡②（2026-12-02，R3，approve with changes，0 major / 6 minor / 5 nit；全部处理）

1–5. （minor）host-test 缺口，各有一个能同时骗过 host-test 与 QEMU 场景的变异 → 补断言：改已有 4 KB 叶子的 protect 置 `*flush`；
   第一个叶子就 ENOMEM 时新建的表还回池；拆分保留 NX 与内存类型；gpa 2 MB 对齐而 hpa 不对齐时只用 4 KB 叶子；
   hpa + len 越过 2^52，以及 unmap / protect 的回绕。
6. （minor）host PAT 读改写只动第 1 项，第 0 / 3 项依赖加载器没改过 → 整体写入复位值（第 1 项为 WC），ADR-0034 同步。
7. （nit）`npt_lock` 与 `vm_arch_mem_region` 的注释、Makefile 的规则注释与 `vm_mem.h` 依赖。
8. （nit）spec 的 NPF 格式与时序图的 `TLB_CONTROL` 值。
9. （nit）ADR-0034 修订不用行号引用。
10. （nit）NPF 消息加 `vcpu=`；与 `park()` 的消息保持不同（`npt.txt` 的 `!SVM exit 0x` 靠它）。
11. （nit）`npt_unmap` 对大段 4 KB 范围逐叶回收较慢，与 arm64 相同，不改。

审查者的变异：host-test 抓到 20 个、漏 6 个（即 1–5）；QEMU 场景抓到 NXE 缺失、NPF 不停、PROTECT 无效 / 忽略 W、
拆分不抄属性、不拆分直接改整个 2 MB、lookup 不加偏移；漏掉的 `TLB_CONTROL`、host PAT、锁外清根属于 TCG / 竞争的已知限制。

## 验收

- `make test-x86` 三次运行都绿（含新的 `npt.txt`）；host-test `npt_test` 绿；`make test`（ARM）、`check-arch-boundary`、
  `test-x86-stub` 不变绿。
