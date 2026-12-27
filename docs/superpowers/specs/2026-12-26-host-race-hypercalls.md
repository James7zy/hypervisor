# 多线程 host 测试第二步：hypercall 与带 vGIC 的拆除

- 状态：完成
- Jira：HV-8（追踪与安全）

## 问题

第一步（[多线程竞态测试](2026-12-26-host-race-test.md)）只覆盖 vGIC 的 SPI/SGI 路径，以及拆除对四种中断来源。下面这些路径仍只有单线程测试或读代码：
- Service VM 的几个 vCPU 同时对同一个 VM 发 hypercall（创建、亲和、映射、分配设备、注入、暂停、复位、销毁）；
- Stage-2 表的修改与查表并发，页池的分配与归还；
- VM 复位、销毁与真实 vGIC 并发，同时直通线在绑定和释放。

## 方案

1. 复用第一步的线程化 percpu、TSan 规则和 SKIP 规则；编译真实源文件，不为工具改弱代码。
2. 假的 arch 在每个请求发生的地方检查前提（这是并发运行里唯一能检查的地方），收尾时核对没有残留。
3. 每条 TSan 报告判定：真竞争先有失败用例再修；有意的无锁读，写方和读方改成原子访问。

## 不做

- arm64 弱内存序、x86 的 vLAPIC / NPT。
- 把 TSan 的死锁检测放进仓库：只在仓库外用过一次（见“还开着”）。

## 两个测试

| 测试 | 线程 | 真代码 | 检查 |
|---|---|---|---|
| `hcall_race_test` | 3 个 Service VM 线程随机发 hypercall；1 个线程当 guest 的 pCPU，确认暂停并做一次 MMIO 等待；1 个线程像 `GPA2HPA` 那样查表 | `hypercall.c`、`vm_lifecycle.c`、`vm.c`、`virq.c`、`ptdev.c`、`irq_owner.c`、`io_req.c`、`pci_vdev.c`、`vcpu_state.c`，arm64 的 `s2_table.c` 和真实页池 | 表的修改只在生命周期锁下、对 CREATED 或已停的 VM；create 只在 EMPTY 的槽上；拆除只对 CREATED 或已停的 VM；中断只进有 vCPU 开着、没拆的 VM。收尾时每个 VM 销毁再创建：不剩表页、绑定和线；没有已启动的 VM 违反亲和规则共用 pCPU |
| `vm_vgic_race_test` | 每个 pCPU 一个线程：guest 的两个 vCPU 在真实 vGIC 上运行；Service VM 复位、或销毁再创建它，并在运行中的 guest 上绑定、释放直通线 | `vgic.c`、`vgic_v3_mmio.c`、`vgic_sgi.c`、`vgic_lr_place.c`、`vm_lifecycle.c`、`virq.c`、`ptdev.c`、`irq_owner.c`、`io_req.c`、`vcpu_state.c`、页池 | guest 只取这一次启动使能并发送过的 SPI（直通线可以为下一个 guest 再触发一次，不算）；HW 链接的 LR 只链本 VM 这次启动持有的线；释放后的线在 GIC 上是禁用、非 Active 的 |

- 三个 guest：一个静态 VM，两个 post-launched VM。后两个的 RAM 只在 1 MB 窗口里，争 pCPU 2..5。
- `hcall_race_test` 的表是 `s2_table.c` 加测试里的一把锁，对应 `stage2.c` 的 `s2_op_lock`；`stage2.c` 本身不在测试里。
- `vm_vgic_race_test` 的拆除先暂停 guest：每个 vCPU 的 pCPU 在安全点 `vgic_save` 后等待；复位时跑 `vgic_vm_reset`，待决集合在 `vcpu_arch_destroy` 清掉。物理 GIC 是每个 SPI 一个标志。
- 参数：`HCRACE_OPS`（每线程调用数，默认 20000）、`HCRACE_ROUNDS`（默认 4）、`HCRACE_SEED`；`VMVGIC_OPS`（Service VM 调用数，默认 1200）、`VMVGIC_SEED`。
- 两个测试都进 `make host-test`，缺 TSan 时和第一步的两个一起 SKIP。

## 发现：锁下写、锁外读的四处

RED 时 `hcall_race_test` 50 次全失败（发现的竞争每次都报）。把它们抑制掉后 50/50 通过，最长 907 ms（`red/repeat50.txt`）。报告的配对见 `red/reports/hcall-tsan-pairs.txt`。

| # | 字段 | 锁下的写方 | 锁外的读方 | 修复（43430c9c 时的哈希） |
|---|---|---|---|---|
| R1 | VM 的生命周期状态 `lc` | `create_locked`、`vm_start`、`vm_reset`、`destroy_locked`（生命周期锁） | `VM_QUERY`；别的 VM 的亲和检查（只拿亲和锁） | fffddd83 |
| R2 | post-launched VM 的配置：`m->config` 指针与 `launch_cfg` 的 pCPU、vCPU 数、rt | `create_locked` 复制整个结构、移指针；`vm_set_affinity` 改字段 | 调度器每一轮的 `vm_has_pcpu`、`VM_QUERY`、别的 VM 的亲和检查、`vm_set_affinity` / `vm_set_mmio_window` 的入口检查；`IO_REQ_DONE` 在拿锁前查 vCPU 数 | 4c0af0a7 |
| R3 | vCPU 的 I/O 等待标志 `io_wait.active` | 阻塞在转发访问上的 vCPU 自己 | Service VM 的 `IO_REQ_DONE`，状态不是 BLOCKED_IO 时 | 37d43af9 |
| R4 | VM 的 Stage-2 根 `s2_root` | `stage2_init`，原来在放掉表锁之后写 | 表的修改、查表、MSI 的查表，都在表锁下读 | d7019dba |

### R1：生命周期状态

- 后果：C11 的数据竞争，编译器可以撕裂或重读这次 store。亲和检查看到“已创建”之后，还要读这次 create 设的 pCPU 和 rt；原来没有先后关系，可能读到旧值（推断：提交说明只写了要求的顺序，没有写出现过的错误）。
- 修复与内存序：所有写方改成原子 store。create 的 store 用 **release**，亲和检查已有的 acquire load 看到 CREATED 时，一定也看到前面设的字段。其余 store 用 **relaxed**，读方不从它们取别的东西。

### R2：post-launched VM 的配置

- 后果：结构复制和字段写入，与调度器、`VM_QUERY`、别的 VM 的亲和检查的读竞争；第一次 create 把指针移到副本上，也在竞争。`IO_REQ_DONE` 在拿锁之前用 vCPU 数检查参数，一次亲和修改可以夹在中间。
- 修复与内存序：
  - 整个结构只在没人读副本时复制（`m->config` 还没指过去）；之后的 create 只重设设备模型会改的字段，其余是板级配置，不会变。
  - 指针用 **release** 发布，只在变化时写；锁外的读方用 **acquire** 读指针。
  - 锁外读的字段（pCPU、vCPU 数、rt）用 **relaxed** 原子 store / load（`launch_affinity`）。
  - `IO_REQ_DONE` 改在它本来就拿的生命周期锁下查 vCPU 数。调度器的路径不加锁。

### R3：I/O 等待标志

- 交错：vCPU 先置标志，再用 release 进入 BLOCKED_IO，输掉竞争时再清标志。完成方先 acquire 读状态，再在生命周期锁下读标志；读到的状态不是 BLOCKED_IO 时，vCPU 可能正在写这个标志。arm64 与 x86 都是这样。
- 修复与内存序：这几处的 store 和 load 改成 **relaxed**。顺序不变：等待字段和标志都在 release 之前写，看到 BLOCKED_IO 的完成方一定看到它们。

### R4：Stage-2 根

- 后果：一个新 VM 的根在放掉表锁之后才写，和另一个 VM 名义下已经在进行的表操作竞争。
- 修复：建表成功后，在表锁里写根，和 x86 后端一样。锁本身给出顺序，不另选内存序。
- 怎么发现：RED 的 TSan 配对里没有它，`hcall_race_test` 也不跑 `stage2.c`。推断是读代码发现的，日志里没有来源。

## 定向用例：改路由时释放

`vm_vgic_race_test` 的 `case_release_in_reroute`：guest 写 IROUTER 改路由，`vgic_v3_mmio.c` 在 `pt_lock` 下先禁用直通线、改目标、再使能。测试让改路由停在禁用里（假 GIC 的 `gic_spi_disable` 里的钩子），等释放开始后再等至多 50 ms。释放必须等改路由结束；否则改路由会把 guest 已经不持有的线重新使能。用例最后要求线是禁用的、已不绑定。

把 `vgicd_spi_unbind` 的 `pt_lock` 去掉（植入 unbind），这个用例 3/3 失败；RED 时随机部分跑 6 × 10000 次调用都没找到它，所以加了这个用例。

## 植入的竞争

| 植入 | 测试 | RED：找到所需时间（3 个种子） | 只靠不变量能否找到 | 修复之后（`green/plants/`，3 次） |
|---|---|---|---|---|
| `HC_VM_IRQLINE` 不拿 `irq_lock` | `hcall_race_test` | 0.10 s，TSan，3/3 | 能（中断进了已死的 VM） | TSan 3/3 |
| `MEM_REGION` 在生命周期锁外改表 | `hcall_race_test` | 0.11 s，TSan，3/3 | 能（锁外或 VM 未停） | TSan 3/3 |
| `INJECT_MSI` 在 `irq_lock` 之前查 `irq_shut`（先查后用） | `hcall_race_test` | 0.10 s，TSan，3/3 | 能（MSI 进了已死的 VM） | TSan 3/3 |
| `PTDEV_ASSIGN` 不拿生命周期锁 | `hcall_race_test` | 0.12 s，TSan，3/3 | 不能（2 个种子） | TSan 3/3 |
| `PTDEV_RELEASE` 不拿生命周期锁 | `hcall_race_test` | 找不到：`ptdev_lock` 已经护住 | 不能 | 3 次都通过 |
| `vm_reset` 不调 `dm_irq_shut` | `vm_vgic_race_test` | 0.10 s，TSan，3/3 | 不能 | TSan 3/3 |
| `ptdev_irq` 不拿 `irq_lock` / 不查 `irq_shut` | `vm_vgic_race_test` | 找不到（arm64 容忍它） | 不能 | TSan 2/3 |
| `vgicd_spi_unbind` 不拿 `pt_lock` | `vm_vgic_race_test` | 找不到（6 × 10000 次调用） | 不能 | 定向用例 3/3 |

`PTDEV_RELEASE` 这一项不算漏检：它本来就有另一把锁护着。`ptdev_irq` 那一项在修复之后的树上 3 次里抓到 2 次，靠运气；修复之后的植入日志没有记时间。

## 运行次数

| 运行 | 规模 | 结果 |
|---|---|---|
| `make host-test` 的短跑 | `hcall_race_test` 4 轮 × 20000 次调用 × 3 线程；`vm_vgic_race_test` 1200 次 Service VM 调用 | 每个提交 PASS（`green/pc-*/host-test.log`；新测试在 43430c9c 上：hcall_race 与 vm_vgic_race 都 PASS） |
| RED 重复 50 次 | 默认参数 | hcall_race 抑制已发现的竞争后 50/50（最长 907 ms）；vm_vgic_race 50/50（最长 1861 ms） |
| D 上长跑，开 TSan 死锁检测 | hcall_race 8 次 × 8 轮 × 200000 次调用；vm_vgic_race 8 次 × 40000 次调用 | 都 8/8 PASS，0 条 TSan 警告（`red/reports/long-*-dd.log`） |

D 上的长跑是 RED 的树加抑制文件和锁注解补丁（`red/dlong.sh` 用 `hcfixed.supp` 与 `-DHOST_DD`），不是最终的树。

## 验证

- `make host-test`：每个提交 PASS（`green/pc-*`）。
- 构建：arm64、RK3588、x86 SVM / VMX 和 arch 边界检查的日志在 `green/builds/`。都是 0 警告（安静模式，日志为空即没有警告），arch 边界检查 PASS。
- D 上门禁：和 [OP-TEE 中介层随机测试](2026-12-26-optee-med-fuzz.md)叠在一起跑，全部通过：`make test`、`make test-linux` 3 次、`test-hsm-fuzz`、30 分钟长跑、x86 的 `test-x86` / `test-x86-dm` / `test-x86-linux`（SVM、VMX）。
- RK3588：通过，用了 2 次上电（第一次因为断电前没有 `sync`，文件是空的，没有结果）。Linux 回归正常，VM1 重启到第一个提示符 1.4 秒。反复创建、销毁 VM2 计划 6 次，只跑了 1 次且正常：驱动脚本的检查误把“refused 0”当成错误而停下。剩下 5 次放进 PCI 配置空间随机测试那一片的板上运行。
- 独立评审：PASS，没有 Minor 以上的问题。`stage2_region_op` 的无锁 NULL 检查和其余普通读者（`hv_shell`、`sched.c`、`restart_pending`）逐个确认无害，前者补了注释。

## 还开着

1. **锁外的普通读**：
   - `hv_shell` 显示 VM 时普通读 `m->config` 的 pCPU 和 vCPU 数；
   - `sched.c:573` 的调度转储普通读 `vm[i].config->nr_vcpus` 和 `vcpu_pcpu`；
   - `restart_pending` 普通读 `vm[i].config->vcpu_pcpu[0]`。
   都在 R2 的写方之外读同样的字段。前两处是调试输出；`restart_pending` 在调度器的路径上，但只读静态 VM 的配置（推断：重启只对静态 VM）。
2. **`stage2_region_op` 的 NULL 检查**：入口在表锁外读 `m->arch.s2_root`。R4 之后根在锁里写，这次读仍在锁外。
3. **vITS / LPI**：两个测试都没有 vITS。
4. **静态 VM 的重启**：hypervisor 自己重建静态 VM 的路径（`vm_guest_stop` 的重启）不在测试里。
5. **`stage2.c` 本身**：测试用的是 `s2_table.c` 加自己的锁，真正的 `stage2.c` 没有在查表线程下跑过。
6. **死锁检测**：TSan 的锁序检查只在仓库外用过一次（给 ticket lock 加 `__tsan_mutex_*` 注解的补丁 `red/spinlock-tsan-annotate.patch`，D 上 16 次长跑，0 条警告）。仓库里的测试不检查锁序。
