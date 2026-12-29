# Stage-2 并发测试与两处表项发布缺陷

- 状态：完成
- 基线：develop 894b12a4
- 提交：0403d314（D1）、81b7c135（D2）、31204558（测试）
- 缺陷经过：[调试记录](../../debug/2026-12-27-stage2-table-page-order-flush.md)

## 问题

`mmu/stage2.c`（锁、TLBI、翻译入口）承担 VM 之间的内存隔离，但之前没有任何 host 测试编译它。
`s2_test`、`hcall_race_test` 只覆盖下面的 `s2_table.c`，锁和失效由测试自己伪造。
本片让真实的 `stage2.c` 跑在带 TLB 模型的假硬件上，并修掉读代码时找到的两处缺陷。

## 发现

行号按基线。“推断”指按架构规则推出、没有在硬件上测到。

| # | 位置 | 场景 | 结论 |
|---|---|---|---|
| D1 | `s2_table.c:110`、`:303` | 新表页先清零（或填 512 项），再写父表项，中间没有次序保证。VM 暂停或 CREATED 时设备可能还在 DMA，MEM_REGION 会改它的 SMMU 域；SMMU 可能先看到父表项，再读到表页里上一个域的叶子 | **已修**（0403d314）。DMA 落到别的 VM 的页是推断。CPU 侧无后果：目标不运行，收尾的 TLBI 会清掉推测走表的结果 |
| D2 | `s2_table.c:177-184` | MAP 的第一个叶子就耗尽表页：刚挂上的 L2 还回池，却不要求失效。走表缓存里若留着指向它的项，这页分给别的 VM 后，本 VM 就用别人的表翻译 | **已修**（81b7c135）。真机上要求暂停 VM 所在的 pCPU 在这段窗口内推测走表（推断）。SMMU 侧已被 `block_all` 盖住 |
| D3 | `s2_split_entry` | 块拆成表没有 break-before-make，而直通设备可能在运行 | **已知缺口，不破坏隔离**：输出地址不变；设备自己对这一块的访问可能中止或出错（推断）。补 BBM 会让正常 DMA 在中间态缺页。只改正了注释 |

读过、没有问题：
- 销毁先还页、后 TLBI：在同一把锁内，锁放开前页分不出去。
- 建表失败不 TLBI：这个根从未写进 VTTBR。
- VMID 固定绑在槽位上：首次 load 在切换 VTTBR 之后做本地 `vmalls12e1`。
- 不持锁读 `s2_root`：调用方都持目标的生命周期锁。
- 锁外使用翻译结果（OP-TEE、MEM_REGION）：VM 自己的 vCPU 在上下文里，或来源是 Service VM 固定的 RAM。
- SMMU 与 CPU 不共用页池、根和 VMID。

只上报、不在本片：
- `vgic_its.c:82`（`its_mem`）：MSI 注入在表锁外读 guest 表，另一个 Service VM vCPU 可以同时 UNMAP 这页。这条路径只读，读到的值会再校验。低。
- `hypervisor/common/vm/vm_memmap.c`：产品里没有调用方，只有它自己的单元测试。是否删除另行决定。

参考实现：xvisor 每次写表项后 `dsb ishst`；bao 挂表后有写屏障，但先挂表后清零，不能照搬；ACRN 的 `split_large_page` 先填表再挂表，没有显式屏障。

## 产品改动（`s2_table.c`、`s2_table.h` 的注释）

1. `s2_set()`：用 store-release 写表项，7 处写已挂上的表的存储都改用它（建表、叶子、回收、拆块、清除、改属性、拆根）。
2. `s2_map` 失败分支置 `*flush = true`。
3. 改正拆块处的注释（D3），`s2_table.h` 写明失败的 map 也会要求失效。

**为什么 store-release 够用**
- 它保证：看到新父表项的观察者，也看到之前写好的表页。arm64 上编成 `stlr`，反汇编里有 10 条，改之前没有（`green/dis-c0.txt`、`dis-c3.txt`）。
- TSan 验证了次序在 C 层面成立：改成 relaxed 就报竞争（m2、m3）。
- **推断**：`stlr` 的次序覆盖该地址共享域内的观察者，SMMU 的走表也算在内；它的表在 EL2 是 Normal Non-cacheable，按 Outer Shareable 处理。写这一片时没有查 Arm ARM 和 SMMU 规范原文。若原文不支持，改成挂表前 `dsb st`，与 `smmuv3.c` 的 `publish()` 一致。

不改 `stage2.c`、`smmuv3.c`、接口和 ABI。

## 测试：`tests/host/stage2_race_test.c`

编译真实的 `stage2.c`、`stage2_build.c`、`s2_table.c`、`smmuv3.c`、`iommu.c`、`pgpool.c`、`hypercall.c`、`vm_lifecycle.c` 及其依赖。

**垫片** `tests/host/stage2_race_asm.h`（强制包含）
- 用汇编宏定义 `mrs`、`msr`、`tlbi`、`dsb`、`isb`，每条变成对模型的一次调用。产品的汇编文本原样生效，改一条指令模型就能看到；没有宏的指令汇编不过。
- 锁钩子也在这里：每次 `spin_lock` 是模型的一步。表锁是 `stage2.c` 的静态变量，拿不到地址，所以没有用 `vgic_race_spinlock.h`。等锁的一方让出 CPU。

**TLB 模型**
- 每个 pCPU 和 SMMU 各有一组项：叶子，以及指向表页的走表项。
- TLBI 按指令名和生效的 VTTBR 决定清谁；之前要有 `dsb ish`，到之后的 `dsb ish` 才完成，并等每个 pCPU 当前的走表结束。
- 勘误 2441007：第一轮之后还有“在途的写”，第二轮 TLBI 才清掉。
- SMMU 命令到 `CMD_SYNC` 才生效。命令在 PROD 写之前的 `dsb st` 处取走，PROD 的值在下一条命令时核对。

**不变量**
- I1 访问只到达本 VM 拥有的页，权限不超过映射。
- I2 分出去的表页没有缓存项还指着它。
- I3 无数据竞争（走表用 acquire 读）。
- I4 hypercall 返回时，本 pCPU 的 VTTBR 是原来那个。
- I5 set/way 清理只碰仍映射着的页。
- I6 重启恢复 RAM 期间，没有谁能访问该 VM 的 RAM。
- I7 结束时每个 VM 都能销毁再创建，表页一页不少。

**定向用例**（15 个，各在自己的进程里）

| 用例 | 内容 |
|---|---|
| `enomem_walk` | 只剩 1 页时 MAP，还页处走表，VM3 用掉这页，VM2 再访问（D2） |
| `link_order_cpu`、`link_order_smmu` | 走表线程在每个停顿点走新表和刚拆的块（D1，靠 TSan） |
| `unmap_reuse` | 两个 pCPU 的 TLB 都有这页，UNMAP 后页给别的 VM |
| `split_enomem` | 要拆两块、只够一块：翻译不变，已失效 |
| `map_rollback` | MAP 中途耗尽，什么都不留 |
| `protect_ro` | 改只读后写被拒，`stage2_ram_gpa2hpa` 不收 |
| `flush_steps` | 失效序列的每条指令前，所有 pCPU 都走表 |
| `destroy_lookup` | 查询拿表锁之前 VM 被销毁 |
| `vmid_reuse` | 空闲 pCPU 沿旧根继续走，VMID 再次使用 |
| `clean_unmap` | 两段清理之间 UNMAP |
| `dma_unmap` | 设备挂着时 UNMAP 块内一页，域拆掉再建 |
| `dma_detach` | 两个设备只收回一个，后面没有 TLBI 替它完成 `CFGI_STE` |
| `dma_block` | 域跟不上 MAP 时，设备被挡住 |
| `scrub` | hypervisor 重启静态 VM，恢复 RAM 期间访问失败 |

**随机轮**：默认 4 轮，每个 Service VM pCPU 每轮 1500 步，TSan 下 6 个线程（两个 Service VM pCPU、两个 guest pCPU、一个 EL2 读者、一个 DMA 设备）。每类事件都要出现过，否则判失败。
参数：`S2RACE_CASE=<名>`（`random` 只跑随机轮）、`S2RACE_OPS`、`S2RACE_ROUNDS`、`S2RACE_SEED`。

## 结果

**修复前**（只有测试提交，当时 14 个用例，各 5 次，`red/base-directed.log`）：`enomem_walk`、`link_order_cpu`、`link_order_smmu` 各 5/5 失败，其余 11 个 0/5。`dma_detach` 是后来补的，在修复前的代码上 3/3 通过（见“验证”）。

**修复后**

| 运行 | 结果 |
|---|---|
| 15 个用例各 20 次（`red/v2-directed-20x.log`） | 0 失败 |
| 最终测试，50 个种子（`red/v2-50x1.log`） | 0 失败 |
| 14 个用例的版本，200 个种子单份、200 个种子三份并行（`green/loop-200x1.log`、`loop-200x3.log`） | 0 失败 |
| `make host-test`（`red/v2-host-test.log`） | PASS |

**变异**（`red/mutants-v2.txt`）：m1–m21 共 27 个，全部被抓到；另有 1 个存活。

| 变异 | 抓到它的定向用例 |
|---|---|
| m1 去掉 D2 的失效 | `enomem_walk` |
| m2、m3 建表、拆块改成 relaxed | `link_order_cpu`、`link_order_smmu` |
| m4 只在成功时失效 | `enomem_walk`、`split_enomem` |
| m5a、m5b 去掉写 VTTBR 后的 `isb`（切换、恢复） | 6 个；14 个 |
| m6 去掉 TLBI 前的 `dsb` | 7 个 |
| m7a、m7b、m10 去掉第一轮、第二轮后的 `dsb`，去掉整个第二轮 | 各 6 个 |
| m8、m9 换成 `vmalle1is`、`vmalls12e1` | 各 7 个 |
| m11 不恢复 VTTBR | 14 个 |
| m12 销毁不失效 | `vmid_reuse`、`dma_unmap`、`scrub` |
| m13a、m13b 查询、销毁不拿表锁 | `destroy_lookup`；只有随机轮 |
| m14 RAM 查询不看属性 | `protect_ro` |
| m15 清理不拿表锁 | `clean_unmap` |
| m16 分页不清零 | 4 个 |
| m17 UNMAP 不跟进 SMMU 域 | `link_order_smmu`、`dma_unmap` |
| m18a、m18b SMMU 的 TLBI 不等完成；拆域不发 TLBI | `dma_unmap` |
| m19 空表页不还池 | 4 个 |
| m20a、m20b detach 不等完成；不发 `CFGI_STE` | `dma_detach`；另加 `dma_unmap` |
| m21a、m21b 不写 PROD；先写 PROD 再 `dsb` | 各 4 个 |
| **存活**：去掉 `stage2_init` 末尾的失效 | 无。销毁时和首次 load 各失效一次，这一次是冗余保护 |

**用时**（一次完整运行）

| CPU | 用时 | 日志 |
|---|---|---|
| 16 个 | 约 1.5 s（50 个种子，最长 1.7 s） | `red/v2-50x1.log` |
| 4 个（`taskset`，2 核 4 线程） | 3.2–3.9 s | `arch/cpus.txt` |
| 2 个（`taskset`，同一核的 2 线程） | 5.9–7.8 s | `arch/cpus.txt` |

预算是 5 s：开发机上满足，在只有 2 个 CPU 的 CI 主机上会超。步数没有再减。

## 验证

- 构建：arm64、RK3588、x86（通用、SVM、SVM 直通、VMX）都没有警告，arch 边界检查 PASS（`green/build-*.log`；之后产品代码只改过注释）。
- D 上门禁：和 [vGIC 清除后仍投递](2026-12-27-vgic-late-clear.md)共用一次门禁（0b10a4eb，树 6e6856f0，基线 894b12a4，QEMU 11.1.4，`rk3588-gates/stack2/`）：全部 PASS，没有重跑。`make test`；`make test-linux` 2 次，VM1 重启后内存恢复 4.7 / 4.5 s；长跑 1801 s；host-test 109 PASS；OP-TEE `tee`、`dm_tee`；x86 SVM / VMX 的 `test-x86-linux`。把测试放到 develop 的产品代码上，D1、D2 的三个用例 3/3 失败；`dma_detach` 在那里也通过（它守的是原本就对的代码）。
- RK3588（d5612a78，1 次上电）：常规回归 PASS；DM 创建 / 销毁 VM2 5/5，固定页数每次回到 0。板上没有专门触发 D1、D2 的步骤。
- x86 不编译 `arch/arm64`，没有跑 x86 门禁。

## 已知缺口

1. **D3**：设备运行时拆块没有 break-before-make。**2026-12-27 已裁定，不改代码**：只有部分撤回 SMMU 的块时会这样拆，HSM ioctl 能做到，但仓库里没有程序这样做；理由、触发条件和以后的首选方案见[拆块 spec](2026-12-28-stage2-live-split.md)。
2. **弱内存序**：TSan 只查 happens-before，不能证明 `stlr` 对 SMMU 走表足够（见上面的推断）。
3. **照抄的胶水**：`guest/vm.c` 不编入，`vm_arch_*` 和 vCPU load 的失效顺序是测试里的副本；原文件改了，测试不会知道。
4. **不模拟的部分**：缓存内容、FWB、页池与 RAM 重叠的检查。OP-TEE 只覆盖翻译入口，中介层由 `optee_med_*` 覆盖。
5. **SKIP**：没有 TSan 或 `setarch -R` 被拒时，和其他 TSan 测试一起跳过，D1、D2 就没有回归保护。
   2026-12-28 补：D2 现在另有 `s2_model_test`、`stage2_model_test` 覆盖，不需要 TSan；D1 是写入次序，仍只靠本测试。TLB 模型已移到 `tests/host/stage2_hw_model.h`，与 `stage2_model_test` 共用（[参考映射测试](2026-12-28-stage2-model.md)）。
