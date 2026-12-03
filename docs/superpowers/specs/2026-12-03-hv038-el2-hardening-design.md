# HV-038：EL2 自身内存加固（W^X，guest 内存默认不映射）

**状态**：实现完成，待关卡② 审查（2026-12-03）。
**Linear**：H-189。**架构覆盖**：ARM（qemu_virt）。x86 只加了恒等实现的同名钩子，NX/SMEP/SMAP 见“不做”。
**时间盒**：1 天（12-03 → 12-04）。盘点结果见下：EL2 访问 guest 内存的路径只有 3 条，(1)(2) 都在时间盒内完整交付，没有按“窄版”降级。

## 现状（`git grep` 核实）

- `el2_mmu.c` 只有一张 L1 表，全是 1 GB 块：
  - `L1[0]`：Device，XN。
  - `L1[1]`：hypervisor 镜像所在的 1 GB。整块可读写、可执行。ADR-0017 当时把 W^X 推迟了。
  - `L1[2]`/`L1[3]`：guest RAM（`0x80000000`–`0xFFFFFFFF`），可读写，XN。这是 HV-023a 为 ISV=0 取指加的（ADR-0029 决定 5）。
- `SCTLR_EL2` 只置了 `M|C|I`，没有 `WXN`。
- SVM profile 的 guest RAM（`0x40200000`）和镜像在同一个 1 GB 里，所以 `L1[1]` 也映射了它。

## 盘点：EL2 对 guest 内存的全部访问

| # | 位置 | 访问 | 处理 |
|---|---|---|---|
| 1 | `vmexit/data_abort.c` `guest_insn_fetch` | ISV=0 时从 guest PA 读 4 字节指令 | 经窗口映射：map → 读 → unmap |
| 2 | `common/vm/vm.c` `vm_init` | 静态 VM 的启动镜像从 RAM 拷到 `boot_copy_pa`（HV-047） | 经窗口映射源区间 |
| 3 | `common/vm/vm_lifecycle.c` `vm_restart` | 整块 RAM 重写、清零，再做 dcache clean（HV-047） | 经窗口映射整块 RAM |
| — | `boot_copy_pa` 本身（`0xD0000000`，80 MB） | 上面 2、3 的另一端 | 是 hypervisor 自己的内存，不在任何 VM 的 RAM 里（`vm_boot_image_ok`）。按 2 MB 块恒等映射，RW，XN |
| — | io_req 页 | 映射进 Service VM Stage-2 的共享页 | 在镜像 `.bss` 里（`io_req.c`），属于 hypervisor 自己的内存，照常映射 |
| — | Stage-2 页表、`pgpool` | | 都在镜像 `.bss` 里 |
| — | hypercall 参数 | | ARM 上全部用寄存器传。`HC_VM_MEM_REGION` 的 GPA 只做 Stage-2 软件查表，EL2 不解引用 |
| — | hv_trace / sbuf | | ARM 上不存在（grep 无结果） |
| — | QEMU 放在 `0x40000000` 的 DTB | | `hypervisor_main` 用 `(void)dtb_phys` 丢掉了，不映射 |
| — | 设备 | GIC、PL011、以后的 SMMU | 仍是 `L1[0]` 一个 Device 块，不变。SMMUv3 驱动（另一张票）在 `0x09050000`，已在这个块里，直接可用 |

## 决定

### 1. W^X

镜像所在的 2 MB 改为 4 KB 页（L1 → L2 → L3）。链接脚本把 `.text`、`.rodata`、`.data` 的起点各对齐到 4 KB，并导出 `__text_start`、`__rodata_start`、`__data_start`。

| 区间 | 权限 |
|---|---|
| `.text` | 只读，可执行 |
| `.rodata` | 只读，XN |
| `.data`、`.bss`、栈（直到 `__stack_top`） | 读写，XN |
| 同一 2 MB 里的其余地址（DTB、镜像之后） | 无效 |

`SCTLR_EL2.WXN=1`：可写页一律不可执行，与描述符里的 XN 各自独立。描述符写错时还有这一层兜底，变异 3 验证了这一点。

新描述符都置 `AP[1]`：只有一个特权级的翻译体系里它是 RES1，Xen 的 `mfn_to_xen_entry` 也这样做。

纯计算放在 `el2_pt.c`，没有系统寄存器，host 直接编译它测试：`el2_pt_image_page` 算页属性，`el2_pt_span` 算窗口跨几个块。`el2_mmu.c` 只负责写表、TLBI 和寄存器，与 `s2_table.c` / `stage2.c` 的分工相同。

### 2. guest RAM 默认不映射

`L1[2]`、`L1[3]` 的 1 GB guest RAM 块撤掉；SVM 的 RAM 本来在 `L1[1]` 里，现在 L2 里对应的项也是无效的。

EL2 访问 guest RAM 只走一个入口，是新增的 arch 钩子（`include/cpu.h`）：

```c
void *cpu_arch_map_ram(uintptr_t pa, size_t len);   /* NULL：当前不能映射 */
void  cpu_arch_unmap_ram(void *va, size_t len);
```

ARM 的实现是每个 pCPU 一个私有窗口：

- 位置：`L1[256 + pCPU]`，VA 从 256 GB 起，离本板所有恒等映射的 PA 都很远。每个窗口有自己的 L2 表，最多 1 GB，用 2 MB 块映射，Normal WB、RW、XN。
- map：写入本 pCPU 的 L2 项，然后 `dsb ishst; isb`。从无效改成有效，不需要 TLBI。
- unmap：清掉这些项，然后 `dsb ishst`，逐块 `tlbi vae2is`，再 `dsb ish; isb`。用 IS 是因为别的 PE 的 TLB 也可能缓存了这些项。
- 不需要锁、不需要引用计数：窗口是 pCPU 私有的，只有它自己写。
- 不支持嵌套：同一 pCPU 上第二次 map 返回 NULL。三条路径都不嵌套：都在关中断的上下文里，EL2 也不会在 map 和 unmap 之间换 pCPU。
- 窗口按 2 MB 取整，所以会多露出最多两侧各 2 MB 的 guest 内存，但只有本 pCPU 能看到，而且只在这一次访问期间。

x86 的实现直接返回 `pa`，和改动前的行为一样，记成已知缺口（见“不做”）。

为了让窗口在 `vm_init` 里就能用，`head.S` 在进 C 之前把 boot CPU 的 `TPIDR_EL2` 设成 `&percpu[0]`，和 secondary 的做法相同。之前要等到 `vm_init` 后半段才设置。

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方（guest_insn_fetch / vm_init / vm_restart）
    participant M as cpu_arch_map_ram（el2_mmu.c）
    participant T as 本 pCPU 的窗口 L2（win_l2[cpu]）
    participant HW as EL2 MMU / TLB
    C->>M: map(pa, len)
    M->>M: el2_pt_span：块数，超过 1 GB 或 len=0 返回 NULL
    M->>T: 窗口在用（l2[0] != 0）？返回 NULL
    M->>T: 写 n 个 2 MB 块（RW，XN）
    M->>HW: dsb ishst，isb
    M-->>C: VA = 窗口基址 + pa 在块内的偏移
    C->>C: 读 / 写 / dc civac
    C->>M: unmap(va, len)
    M->>T: 清 n 项
    M->>HW: dsb ishst，tlbi vae2is ×n，dsb ish，isb
```

各调用方失败时的处理：

| 调用方 | 窗口映射失败时 |
|---|---|
| `guest_insn_fetch` | 返回 false，vCPU 被 park（fail closed） |
| `vm_init` 的启动镜像拷贝 | `BUG` 后停机，和同处的其他配置检查一样 |
| `vm_restart` | VM 保持关闭，返回 `EINVAL`，`restart_poll` 打印 “reboot dropped”。和重建失败的语义相同 |

### GoF 对照

`cpu_arch_map_ram/unmap_ram` 是一个 **Proxy**（保护代理）：调用方拿到的是受控的临时访问，而不是物理地址本身。它用仓库现有的 `*_arch_*` 钩子表达，与 `cpu_arch_dcache_clean` 并列，没有新增间接层。

没有采用的方案：

- **身份映射 + 引用计数开关**：所有 pCPU 共享同一 VA，需要锁；窗口打开时别的 pCPU 也能访问这段内存。
- **独立的只读别名**：做不了 `vm_restart` 的写。
- **Facade 包装库**：调用方只有 3 个，用不上。

## 不做

- **x86 的 NX/SMEP/SMAP 和窗口**：x86 钩子返回 `pa`（带 `shortcut:` 注释），留给 AMD/Intel 子票。
- **安全启动**：XL-008。
- **栈保护页**：没有要求。boot 栈和 secondary 栈仍然紧挨 `.bss`。
- **窗口只读的变体**：取指只读，但 RW 窗口只在本 pCPU 上开 4 字节那么久。不为它加参数。
- **镜像超过 2 MB**：`el2_mmu_init` 遇到会 `BUG`，链接脚本也有 `ASSERT(__stack_top <= 0x40200000)`。触发条件：`.bss` 长到 2 MB 以上（现在 `__stack_top` 是 `0x401be1c0`，已经接近）。到那时 L2 要为镜像多挂几张 L3 表，SVM RAM 的基址也得往后挪。
- **`-mstrict-align` 的重新评估**：ADR-0017 列为可选项，本票不碰。

## 验证

- **新场景 `test-qemu-wx`（进 `make test`）**：新的 `svm_wx` profile 加一个 EL2 钩子（`tests/svm/wx_hook.h`，HVC `0x8600FFFC`）。每次启动先跑非致命检查（探针 0，用 `AT S1E2R/W` 做），再做一次必然让 EL2 fault 的访问。四个致命探针各起一次 QEMU，做法和 `s2bounds` 相同。
  - 探针 0 检查 7 项，全部通过才打印 `[hv] wx probe: PASS (0x0)`：
    1. `.text` 不可写；
    2. `.text` 可读；
    3. `.data` 可写；
    4. guest RAM 的 PA 没有映射；
    5. 经窗口能读到 guest RAM，且读到的字与 guest 自己读的一致；
    6. unmap 之后窗口地址又变成无效；
    7. `WXN` 已置位。
  - 致命探针，期望的 ESR：

    | 探针 | 访问 | 期望 ESR | 含义 |
    |---|---|---|---|
    | 1 | 写 `.text` | `0x9600004f` | 数据写，L3 权限 fault |
    | 2 | 执行 `.data` | `0x8600000f` | 取指，L3 权限 fault |
    | 3 | 执行栈 | `0x8600000f` | 同上 |
    | 4 | 读 guest RAM | `0x96000006` | L2 翻译 fault |

  - 禁止行：`SURVIVED`、`wx checks failed`、`wx probe: FAIL`。
- **host-test**：
  - 新增 `el2_pt_test`：W^X 页属性、窗口跨度的各种边界（跨块、恰好 1 GB、超过 1 GB、回绕）。
  - `vm_lifecycle_test` 新增两项：重启后窗口已关闭；窗口映射失败时 VM 保持 EMPTY，RAM 不动。
- **既有门禁覆盖三条访问路径**：
  - ISV=0 取指：`mmio-isv0`、`mmio-isv0-mmu`、`mmio-isv0-vm1`，以及 Linux 的 virtio；
  - 启动镜像拷贝和重启：`test-linux` 里 VM1 的重启；
  - 另外 `make test-x86`（通用代码有改动）和 release 的 Linux 冒烟。
- **变异**：每项做完都用 `git checkout` 恢复，结果见下节。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 通过（exit 0）；`el2 pt PASS (19 assertions)`，`vm_lifecycle PASS` |
| `make test`（4 项静态检查 + 36 个 QEMU 场景） | 跑了两遍，都通过（exit 0）。第一遍在两处收尾改动（boot copy 对齐检查只对 `boot_len != 0` 生效、注释重排）之前，第二遍在最终 HEAD 上。唯一的 `FAIL:` 行是 pause-fault 有意设置的反向判据。新场景 4 次启动都通过 |
| `make test-linux` | 通过（exit 0，`Linux XVM PASS`）。VM1 经 256 MB 窗口重启，`VM1 rebooted from its boot image`，10.1 s 回到 shell。initramfs 用的是 `/tmp/initramfs-pre-dm014.cpio.gz`，与本分支钉住的 sha256 一致 |
| release Linux 手动冒烟 | VM0 的 shell 经直通的 PL011 回显 `REL_SMOKE_189`；整段输出 0 行 `[hv]` |
| `make test-x86` | 通过（exit 0）。x86 钩子返回 `pa`，行为不变 |
| feat 提交单独检出 | `make host-test`、Linux profile 构建、`test-x86-stub`、`check-arch-boundary` 都是 exit 0 |

镜像布局（SVM profile）：

| 段 | 起始地址 |
|---|---|
| `.text` | `0x40080000` |
| `.rodata` | `0x4008e000` |
| `.data` | `0x40090000` |
| `.bss` | `0x40091000` |

`__stack_top` 是 `0x401be1c0`，在 2 MB 上限之内。

实测的致命探针，与预期一致：

| 探针 | ESR | ELR |
|---|---|---|
| 1 | `0x9600004f` | |
| 2 | `0x8600000f` | `0x40090080`，即 `wx_data_ret` |
| 3 | `0x8600000f` | `0x401be098`，boot 栈 |
| 4 | `0x96000006` | |

变异（每项做完都用 `git checkout` 恢复）：

| # | 变异 | 结果 |
|---|---|---|
| 1 | text 可写（去掉 RO），WXN 保留 | `el2_pt_test` 2 条断言失败。QEMU 里 EL2 一开 MMU 就停了，因为 WXN 让可写的 text 也不能执行。这同时说明 WXN 起了作用 |
| 1b | text 可写，并关掉 WXN | 探针 0 报 `FAIL (0x41)`，探针 1 打印 `SURVIVED`，门禁失败 |
| 2 | RW 页去掉 XN，并关掉 WXN | 探针 0 报 `FAIL (0x40)`。单独启动探针 2 和 3，执行 `.data` 和栈都 `SURVIVED`，门禁失败 |
| 3 | RW 页去掉 XN，WXN 保留 | 门禁仍然通过：探针 2 和 3 照样 fault，WXN 单独就能挡住 |
| 4 | 默认映射 SVM 的 RAM（L2[1]） | 探针 0 报 `FAIL (0x8)`，探针 4 打印 `SURVIVED` |
| 5 | unmap 不清表项 | 探针 0 报 `FAIL (0x20)`。`test-qemu-mmio-isv0` 也失败：第二次取指时窗口还占着，vCPU 被 park |
| 6 | `el2_pt_span` 不拒绝超过 1 GB 的跨度 | `el2_pt_test` 3 条断言失败 |

没有 flake：所有场景都是一次通过，没有重跑。

QEMU 不能代表真机，RK3588 上要再验一次：
- TLBI 的广播；
- WXN 与 I-cache 的交互；
- `AP[1]` 置位后的行为。
