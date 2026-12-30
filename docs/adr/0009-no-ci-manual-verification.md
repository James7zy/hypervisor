# Verify with a three-step manual gate, not an automated test suite

> **Status:** Accepted. **Milestone:** M0.
> **2026-10-30:** host 单测层启用：`make host-test` 用 host gcc 编译同一份
> arch-neutral 源文件跑纯逻辑单测（tests/host/，零依赖）。本 ADR 的三步 gate
> 语义不变，仍是强制验收；host 层是它的下一级快速反馈，不是替代。
> "Considered Options" 里"值得在有可移植逻辑后重访"的条件自此兑现。
>
> **2026-11-07:** 硬件验收拆成两层，第三步"run + observe"被它们取代：
> `make test`（4 项静态检查 + 11 个 QEMU 场景，分钟级，不需要外部镜像）是每次改动的
> 常规门；`make test-linux`（双 VM 真实 Linux 到 shell，前置校验镜像 sha256，单次约
> 10 s–2 min）是切片关卡②与里程碑验收的固定项，**不进** `make test` 聚合（ADR-0016
> 的"可复现验证"靠脚本 + 固定哈希落地，大二进制不入库）。原文"no automated suite"
> 的前提已经过期：自动化门禁存在，只是仍为本地形态、无 CI。
>
> **2026-11-09:** 加入 RAM 边界与启动前权限负向门禁后，`make test` 为 4 项非 QEMU
> 检查 + 15 个 QEMU 目标/18 次启动（s2bounds 三次、s2perm 两次）。host 与 Linux 门仍
> 独立，gate 语义不变；当前计数见[架构入口](../reference/arm/current-architecture.md)，
> 权限证据与 checker 约束见 [ADR-0027](0027-abort-classification-and-startup-permissions.md)。
>
> **2026-11-28:** 单元测试框架选型：**不引入第三方框架**。继续用 `tests/host/` 的
> `TEST_ASSERT` + 每文件独立 runner（零依赖、host gcc 编译同一份 arch-neutral 源文件）。
> 评估过 Unity（单文件、可关 stdio，嵌入式常用）与 cmocka（需 libc/cmake，拒绝）；
> 只有 fixture/测试注册/参数化确实降低维护成本时，才以 ADR 引入 Unity 并迁移现有断言，
> 避免两套并存。新增用例：`tests/host/<name>_test.c` + Makefile 目标并接入
> `make host-test`；硬件行为进 QEMU 场景或 Linux gate。
>
> **2026-12-22:** `make host-test` 的所有测试都在 ASan、LSan、UBSan 下构建和运行（`HOST_SAN` 追加在 `HOST_TEST_CFLAGS` 末尾）。静态链接的 dm-x86 和 hyper-trace-x86 不在其内（[spec](../superpowers/specs/2026-12-22-host-test-sanitize.md)）。
>
> **2026-12-25:** `make test` 为 4 项非 QEMU 检查（check-arch-boundary、test-x86-stub、check-offsets、check-offsets-target）+ 53 个 QEMU 目标：加入 IMPDEF 寄存器场景 `test-qemu-impdef`，之前是 52 个（按 Makefile 的 `test:` 依赖数，不是各处写的 46 个）。有的目标启动不止一次，develop 上一次 `make test` 打出 58 行 `ALL PASS`，本片之后是 59 行（[spec](../superpowers/specs/2026-12-25-arm-impdef-sysregs.md)）。
>
> **2026-12-26:** `make test` 的 QEMU 目标增至 54 个（之前是 53 个）：加入非特权 VM 的 EL2 入口随机场景 `test-qemu-gfuzz`（短版：seed 1，每个 vCPU 1500 步，旁观至 VM1 做完，至多 20 s）。长版和复现某个种子用 `GFUZZ_SEED`、`GFUZZ_STEPS`、`GFUZZ_SECS`、`SVM_TEST_TIMEOUT` 手动运行，不进 `make test`。一次 `make test` 打出 60 行 `ALL PASS`（d5a120fd 上两次实测；之后的修复不增减场景）（[spec](../superpowers/specs/2026-12-26-arm-guest-entry-fuzz.md)）。
>
> **2026-12-26（续）:** QEMU 目标增至 55 个（之前是 54 个）：加入直通 PCI 功能与 vITS 的随机场景 `test-qemu-pfuzz`（短版：seed 1，2000 步）。长版用 `PFUZZ_SEED`、`PFUZZ_STEPS`、`PFUZZ_SECS`、`SVM_TEST_TIMEOUT` 手动运行。一次 `make test` 打出 61 行 `ALL PASS`（[spec](../superpowers/specs/2026-12-26-arm-vpci-fuzz.md)）。
>
> **2026-12-26（再续）:** `make test-linux` 末尾多一轮 30 s、seed 1 的 HSM ioctl 随机测试（`/hsm_fuzz`，在最后一个 `hsm_test` 检查之后）。长版 `make test-hsm-fuzz` 不进 `make test`：用与 `test-linux` 相同的门禁，参数 `HSM_FUZZ_SEED`（默认 1）、`HSM_FUZZ_SECONDS`（默认 60）；换 debug 内核时给 `LINUX_IMAGE`、`LINUX_INITRD`。它不校验固定镜像（复用新的 `linux-gate-build`）（[spec](../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)）。
>
> **2026-12-26（又续）:** `make host-test` 多两个多线程测试 `vgic_race_test`、`irq_shut_race_test`：每个 pCPU 一个线程，在 ThreadSanitizer 下构建（去掉 `HOST_SAN`，TSan 与 ASan 不能同时开），用 `setarch -R` 关掉 ASLR 运行。编译器没有 TSan 运行库或 `setarch -R` 被拒时，打印一行 SKIP（GitHub 上是 warning），不算失败也不算通过。短版是 4 轮 × 20000 步和 5000 次拆除；长版用 `VGICRACE_OPS`、`VGICRACE_ROUNDS`、`VGICRACE_SEED` 与 `IRQSHUT_OPS`、`IRQSHUT_SEED` 在 D 上手动跑（[spec](../superpowers/specs/2026-12-26-host-race-test.md)）。
>
> **2026-12-26（第四次补）:** TSan 下的多线程测试增至 4 个：加入 `hcall_race_test`（3 个 Service VM 线程同时发 hypercall，参数 `HCRACE_OPS`、`HCRACE_ROUNDS`、`HCRACE_SEED`）和 `vm_vgic_race_test`（复位、销毁与真实 vGIC 并发，参数 `VMVGIC_OPS`、`VMVGIC_SEED`），SKIP 规则相同（[spec](../superpowers/specs/2026-12-26-host-race-hypercalls.md)）。
>
> **2026-12-26（第五次补）:** `make host-test` 加入 OP-TEE 中介层的随机测试 `optee_med_fuzz_test`（ASan/UBSan，顺序，可重放）和它的多线程版 `optee_med_race_test`（TSan，和别的 TSan 测试一起，缺 TSan 时 SKIP）。参数 `OPTEE_FUZZ_SEED`（默认 `0xee5eed`）、`OPTEE_FUZZ_STEPS`（默认 100000）（[spec](../superpowers/specs/2026-12-26-optee-med-fuzz.md)）。
>
> **2026-12-27:** `make host-test` 加入直通 PCI 配置空间的双 VM 随机测试 `pci_cfg_fuzz_test`（ASan/UBSan，单线程，可重放；定向用例加种子 1 × 20000 步）。`make test-linux`（arm64）和 `make test-x86-dm` 多一步：VM2 用 FLR 复位借到的 igbvf VF，之后 MSI-X 中断继续、能 ping 通 PF。参数 `PCI_FUZZ_SEED`、`PCI_FUZZ_STEPS`、`PCI_FUZZ_TRACE`、`PCI_FUZZ_DIRECTED`（[PCI 配置空间随机测试](../superpowers/specs/2026-12-27-pci-config-fuzz.md)）。
>
> **2026-12-27（续）:** `vgic_race_test` 接上真实的 `vgic_its.c`、`virq.c`、`ptdev.c`：两条 HW 链接的直通 SPI（边沿、电平）由 Service VM 线程随机绑定和收回，vCPU 0 发 vITS 命令，其他 pCPU 注入 MSI；`vm_vgic_race_test` 也接上 vITS。新参数 `VGICRACE_DIRECTED=0` 只跑随机轮（[spec](../superpowers/specs/2026-12-27-vits-race-test.md)）。
>
> **2026-12-27（再续）:** TSan 下的多线程测试增至 6 个：加入 `stage2_race_test`，在 TLB 模型上运行真实的 `stage2.c`、`s2_table.c`、`smmuv3.c`，先跑 15 个定向用例，再跑 4 轮 × 1500 步随机。SKIP 规则相同。一次约 1.5 s（16 个 CPU），只有 2 个 CPU 时 5.9–7.8 s。参数 `S2RACE_CASE`、`S2RACE_OPS`、`S2RACE_ROUNDS`、`S2RACE_SEED`（[spec](../superpowers/specs/2026-12-27-stage2-race-test.md)）。
>
> **2026-12-27（三续）:** 测试清单不变。`vgic_race_test` 的随机轮在平均每 100 次加锁前睡 20 µs，参数 `VGICRACE_DELAY`（默认 100，0 关闭）；用 `VGICRACE_TRACE` 时要设 `TSAN_OPTIONS=report_bugs=0`（[spec](../superpowers/specs/2026-12-27-vgic-late-clear.md)）。
>
> **2026-12-28:** `make test` 和 `make test-linux` 的清单不变。`make test-hsm-fuzz` 在随机运行之前多一组定向用例（别的进程改动 DM 的 VM2），每次多 20 s（[spec](../superpowers/specs/2026-12-28-dm-foreign-lifecycle.md)）。
>
> **2026-12-28（续）:** `make host-test` 加入 `pt_mmio_win3_test`：`pt_mmio_test` 的三页窗口构建（ASan/UBSan）。QEMU 门禁的清单不变（[spec](../superpowers/specs/2026-12-28-hypercall-gaps.md)）。
>
> **2026-12-28（再续）:** `make host-test` 加入 `iommu_order_vtd_test`、`iommu_order_amd_test`：真实的 VT-d、AMD-Vi 驱动跑在缓存模型上，查走表的单元在内存里会读到什么。QEMU 的 IOMMU 直接读 guest 内存，QEMU 门禁看不到这类缺陷，所以这一项由 host 测试负责。驱动用 `-fsanitize=thread` 插桩但不链接 libtsan（回调由测试实现），因此不带 `HOST_SAN`，也没有 TSan 测试的 SKIP。参数：种子、随机步数。QEMU 门禁的清单不变（[spec](../superpowers/specs/2026-12-28-iommu-table-order.md)）。
>
> **2026-12-28（四续）:** `make host-test` 加入 `gic_v3_test`：真实的 `gic_v3.c` 跑在假的 GICD、GICR 寄存器上，查 RWP 和 redistributor 唤醒的等待会等够、也会放弃。插桩方式与上一条相同（`-fsanitize=thread`，不链接 libtsan），所以被测驱动不带 `HOST_SAN`，也没有 SKIP。QEMU 的 RWP 恒为 0，QEMU 门禁看不到这类等待。门禁的清单不变（[spec](../superpowers/specs/2026-12-28-bounded-hw-waits.md)）。
>
> **2026-12-28（五续）:** `make host-test` 加入 `smmuv3_order_test`：真实的 `smmuv3.c` 跑在一个 SMMU 模型上，查流表、寄存器和事件队列的写入次序，以及 `GBPA`、`CR0` 不应答时的拒绝。插桩方式同上，被测驱动不带 `HOST_SAN`，没有 SKIP。QEMU 一次读完整个 STE，`GBPA` 和 `CR0` 立刻应答，QEMU 门禁看不到这类缺陷。门禁的清单不变（[spec](../superpowers/specs/2026-12-28-smmuv3-config-order.md)）。
>
> **2026-12-28（六续）:** `make host-test` 加入 `trap_fuzz_test`：整个 `handle_exit()` 对照一个独立的架构模型（ASan/UBSan，单线程，没有 SKIP）。先跑定向用例，再跑种子 1–3 各 30 万次退出。参数：`TRAP_FUZZ_SEED`、`TRAP_FUZZ_STEPS`，`TRAP_FUZZ_DIRECTED=0` 去掉定向用例。QEMU 门禁的清单不变，`mops` 场景多一步：EL1 执行 PACGA，要收到 UNDEF 并继续（[spec](../superpowers/specs/2026-12-28-trap-fuzz.md)）。
>
> **2026-12-28（七续）:** `id_filter_test` 改为对照逐字段清单 `tests/host/id_fields.h`（398 个字段）；`trap_fuzz_test` 共用它，并多一项契约检查：EL2 留作陷入的特性，它的 ID 字段必须不可见。没有新的测试程序，也没有 SKIP。QEMU 门禁的清单不变，`mops` 场景多 5 行：guest 读 NMI、PFR2、FPFR0、MMFR3、MMFR4 都是 0（[spec](../superpowers/specs/2026-12-28-id-hidden-features.md)）。
>
> **2026-12-28（八续）:** `trap_fuzz_test` 的契约检查加上 `MDCR_EL2`（有、没有 PMU 的 VM 各一次），并按数值核对它；另有定向用例核对断点和观察点的值、WFI 阻塞还是让出。`gfuzz` 在有 FEAT_IDST 的 CPU 上按 EC 0x18 核对 ID 空间的异常，保留的 ID 寄存器必须读 0，不得有异常。host 与 QEMU 门禁的清单都不变；`-cpu max` 上的 `gfuzz` 是手动跑，不进 `make test`（[spec](../superpowers/specs/2026-12-28-arm-debug-trace-gaps.md)）。
> **2026-12-28（九续）:** `make host-test` 加入两个测试，共约 1.1 s，没有 SKIP（[spec](../superpowers/specs/2026-12-28-lifecycle-model.md)）：
> - `lifecycle_model_test`：真实的调度循环、VM 生命周期、vPSCI、vGIC、定时器和 arm64 保存恢复，在 5 个 pCPU（协程）上按种子随机交错，对照模型（ASan/UBSan）。先跑定向用例，再跑种子 1–40 各 100 万步。参数：`LIFE_SEED`、`LIFE_SEEDS`、`LIFE_STEPS`，`LIFE_CASES=0` 去掉定向用例。改动 `sched.c`、`vm_lifecycle.c`、`vpsci.c`、`irq_handler.c` 或 `vgic.c` 时，手动跑一次种子 1–102 × 2000 万步：默认参数抓不到窄的窗口。同日补：再加 4 个定向用例，两个空闲 vCPU 共用 pCPU 时的让出、睡下和唤醒（[spec](../superpowers/specs/2026-12-28-wfx-exit-jump.md)）；它们也用到 `handle_wfx`，改动 `vmexit.c` 的 WFI 部分时同样先跑这个测试。同日再补：随机部分在运行中就查丢唤醒（检查 47、48），不再只看收尾后的状态；另加 10 个定向用例（[lost-wakes](../superpowers/specs/2026-12-28-lost-wakes.md)）。改动谁置待决、谁唤醒 vCPU 时，手动跑一次种子 1–3000 × 100 万步。同日三补（[lpi-passthrough-model](../superpowers/specs/2026-12-28-lpi-passthrough-model.md)）：模型链接 `ptdev.c`、`irq_owner.c` 和 vITS，加上 6 条直通线、一个功能的 MSI 和 guest 的 ITS 命令，另加定向用例；物理 ITS 仍是槽表桩。模型只查长命令队列的结果，不查它屏蔽中断多久。改动 `vgic_its.c`、`ptdev.c` 时也先跑这个测试，手动跑不少于 20000 个种子。
> - `lifecycle_x86_test`：SVM 后端的真实保存恢复，查重置后的 VM 看不到上一代的 XMM 和 DR。
> QEMU 门禁的清单不变。
>
> **2026-12-28（八续）:** 门禁的清单不变，两条规则（[spec](../superpowers/specs/2026-12-28-wall-clock-scenarios.md)）：
> - **场景内的多轮**：计时判据最多三轮，有一轮达到限值即可；正确性判据每轮都要成立。用到第二轮或第三轮（日志里的 `(round 2)`、`(round 3)`）要写进报告。现在只有 `test-linux` 的看门狗复位和 `test-x86-linux` 的 IPI 计数这样做。
> - **门禁失败后的重跑**：先保存日志，先解释失败。只有拿得出外部原因的证据（不是推断），才可以重跑一次，两次的结果都要报告。拿不出，就按产品或测试的缺陷处理。
>
> **2026-12-28（十续）:** `make host-test` 加入 `s2_model_test`（arm64 Stage-2、FWB、NPT、EPT、VT-d、AMD-Vi 六种表对照同一份参考映射，ASan/UBSan）和 `stage2_model_test`（真实 hypercall、`stage2.c`、`iommu.c`、`smmuv3.c` 跑在 TLB 模型上；表在固定 PA 上，不带 `HOST_SAN`）。都是单线程、按种子可重放、没有 SKIP，合计约 1.5 s。参数 `S2MODEL_SEED`、`S2MODEL_SEEDS`、`S2MODEL_STEPS`，前者另有 `S2MODEL_FMT`。QEMU 门禁的清单不变（[spec](../superpowers/specs/2026-12-28-stage2-model.md)）。
>
> **2026-12-29:** `make test` 的 QEMU 目标增至 57 个（之前是 56 个）：加入 `test-qemu-kick`，一个 VM 的 vCPU 互发 SGI 不停，共用 pCPU 的另一个 VM 仍要拿到安静时 40% 以上的时间。一组里有安静窗口不足一半的 80% 时说明机器忙，换下一组，至多三组；都忙就以“environment”失败，不算通过。`make host-test` 没有新程序：`lifecycle_model_test` 多 4 个定向用例，`LIFE_CROSS=1` 走遍发送方与换入、WFI 的所有交错（默认 97 取 1），改动 `vgic_kick`、`vgic_restore` 或 `sched_loop` 时手动跑一次（[spec](../superpowers/specs/2026-12-29-kick-storm.md)）。
>
> **2026-12-29（续）:** `make test` 的非 QEMU 检查增至 5 项（之前是 4 项）：加入 `check-atomics`，反汇编两块 arm64 板的映像，rk3588 只许有 LSE 原子指令、且不许有 `ST<op>`（Cortex-A76 勘误 1791580），`qemu_virt` 只许有独占指令。它查的是指令，不是公平；公平只有 RK3588 能测。QEMU 目标仍是 57 个。`make host-test` 加 `spinlock_test` 和检查脚本自己的测试（[spec](../superpowers/specs/2026-12-29-el2-lock-fairness.md)）。
>
> **2026-12-29（再续）:** `test-qemu-kick` 加一段兄弟帧 `ISENABLER0` 第 27 位的风暴，按读 CNTVCT 的次数量，门限是安静时的 45%；SGI 两段的门限由 40% 改为 60%。第一组好就通过，两组坏才失败。超时 15 s。`lifecycle_model_test` 多 14 个定向用例（偷时间、扣住的直通线、迟到的 PPI 30），默认种子由 1–40 改为 1–38，运行仍在 2 s 以内。改动 `spi_rearm`、`vgicd_spi_unhold` 或 `vgic_vtimer_mask` 时先跑它和 `vgic_race_test`（[spec](../superpowers/specs/2026-12-29-irq-steal.md)）。
>
> **2026-12-29（三续）:** `make test` 的 QEMU 目标增至 58 个（之前是 57 个）：加入 `test-qemu-msi-storm`，直通的 edu 不停发 MSI，共用 pCPU 的另一个 VM 要拿到安静时的 80%；目标 VM 睡着时不低于 400 ‰；200 个单次 MSI 不丢。`lifecycle_model_test` 链接真正的物理 ITS 驱动，多 39 个定向用例，默认种子由 1–38 改为 1–32，运行仍在 2 s 以内。改动 `gic_its.c`、`vm_arch_msi_settle` 或 `ptdev_msi_*` 时先跑它（[spec](../superpowers/specs/2026-12-29-device-interrupt-storm.md)）。
>
> **2026-12-29（x86）:** `make test-x86` 的 SVM 和 VMX 各多一个场景 `kick`：VM0 的 vCPU 不停地向换下的兄弟发 INIT，共用 pCPU 的 VM1 不受打扰的时间要有对照段（同样的 INIT 发给已停下的 vCPU）的 60% 以上。一般 5 s 跑完，超时 25 s。第一组好就通过，两组坏才失败；都忙就以“environment”失败，不算通过。`wx` 场景加中断窗口自检。`make host-test` 加入 `x86_vintr_test`（INIT、SIPI 对目标 pCPU 的所有交错，至多 4 次切换），改动 `startup_ipi`、`x86_init_take` 或 `x86_exit_hlt` 时先跑它。`make test` 的清单不变（[spec](../superpowers/specs/2026-12-29-x86-kick-window.md)）。
>
> **2026-12-29（x86 续）:** `make test-x86` 的 SVM 和 VMX 再各多一个场景 `storm`（单独跑：`make test-x86-storm`）：VM0 的兄弟 vCPU 不停改写直通 INTx 的 RTE，让高着的线反复触发；共用 pCPU 的 VM1 不受打扰的时间要有对照段（同样的写、线为低）的 85% 以上，150 个单次中断一个不丢。好的组多于坏的就通过，两组坏的失败；风暴每段不到 2500 轮的好组判无效重跑，受扰的组不重跑，至多五组，都无效就以“environment”失败，不算通过。`make test-x86-dm` 现在认 `X86_VMX_OFF`（以前被忽略），并从 hypervisor 内存读 posted interrupt 的发送数：关掉时必须是 0，开着时必须大于 0。`make host-test` 加入 `x86_storm_test`，改动 `ioapic.c`、`vm_arch_ptdev_*` 或 `ptdev.c` 时先跑它。`make test` 的清单不变（[spec](../superpowers/specs/2026-12-29-x86-device-storm.md)）。
>
> **2026-12-29（四续）:** `test-qemu-kick` 再加一段：VM1 的 vCPU 睡着、没有定时器，只等一个直通 SPI，同一 pCPU 上的 vCPU 被兄弟的 SGI 不停打断；最坏等待超过 100 ms 且收到的个数不到安静时的一半，这一组才算坏。第一组好就通过，两组坏才失败；都忙就以“environment”失败。多约 4 s，超时 19 s；场景数不变。`lifecycle_model_test` 的 kick 有了 Active 状态，多 6 个定向用例；默认种子由 1–32 改为 1–28，运行仍在 2 s 以内。模型不再区分 EL2 定时器的优先级，由 `gic_v3_test` 守。改动 `irq_handler.c` 的 kick 分支或 `el2_irq_handler` 时先跑这两个和本场景（[spec](../superpowers/specs/2026-12-29-kick-priority.md)）。
>
> **2026-12-30:** `test-qemu-pmu` 的 VM1（实时）再查 EL1 物理定时器：CNTV 作对照，PPI 30 禁用时必须继续睡，使能后结束 WFI，由兄弟 vCPU 使能，EOI 时仍到期则再来一次。对照同样迟到时以“environment”失败，不算通过。场景数不变。`lifecycle_model_test` 加入 PPI 30，多 21 个定向用例（一个是 PPI 23 的），运行仍在 2 s 以内；`gic_v3_test` 查启动时的分组、优先级和未使能。改动 `vgic_cntp_*`、`vgic_ppi_*` 或 `irq_handler.c` 的 PPI 分支时先跑它们（[spec](../superpowers/specs/2026-12-30-realtime-cntp-wake.md)）。

A bare-metal EL2 hypervisor is awkward to unit-test: most of its behaviour is
only observable on real (or emulated) ARM hardware after a context switch into a
guest, and there is no host runtime to link a test framework against. Standing up
CI and a test harness for a single-developer learning project would be
significant scaffolding before there is much to assert on. But "no tests" must
not mean "no verification" — there still has to be a defined bar a change clears
before it is considered done.

**Decision:** Adopt an explicit, repeatable **three-step manual verification
gate** as the quality bar, documented in `CLAUDE.md`, with no automated suite or
CI:

1. **Build check** — `make` succeeds with **zero warnings** (`-Werror` is on, so
   any warning is a hard failure).
2. **Static inspection** — `aarch64-none-linux-gnu-readelf -h build/hypervisor.elf`:
   the entry point must be `0x40080000` and `.text` must start at `0x40080000`.
3. **Run + observe** — `make run` prints the expected EL2 banner
   (`[hv] Hello from EL2, …`) within a few seconds, and at M3.4 boots through to
   an interactive busybox shell.

### The three-step gate

```mermaid
flowchart TD
    START["Change ready"] --> B["1 · Build check<br/>make (-Werror → any warning fails)"]
    B -->|warning / error| FAIL["✗ not done"]
    B -->|zero warnings| S["2 · Static inspection<br/>readelf -h hypervisor.elf"]
    S -->|"entry ≠ 0x40080000<br/>or .text ≠ 0x40080000"| FAIL
    S -->|invariants pinned| R["3 · Run + observe<br/>make run"]
    R -->|no banner / hang| FAIL
    R -->|"[hv] Hello from EL2 …<br/>(M3.4: busybox shell)"| PASS["✓ done"]

    note["No CI, no test suite.<br/>Everything past 'it booted and printed'<br/>is unguarded → reviewers compensate by inspection<br/>(esp. asm/C offsets, ADR-0003)"]

    classDef pass fill:#e6ffe6,stroke:#0a0;
    classDef fail fill:#fee,stroke:#c00;
    class PASS pass;
    class FAIL fail;
```

## Considered Options

- **Three-step manual gate (chosen)** — matches what can actually be asserted
  without host-side mocking, is fast, and the `readelf` step cheaply pins the two
  invariants (entry point and load address) that a linker-script slip would
  otherwise silently break. Cost: everything past "it booted and printed" is
  unguarded.
- **Automated unit/integration suite + CI** — rejected for now: little of the
  codebase is exercisable off-target, and the harness would cost more than it
  returns at this stage. Worth revisiting once there is portable logic
  (virtqueue manipulation, MMIO decode, PSCI dispatch) that can run against a
  host-side test double.

## Consequences

- **This is a recorded decision, not merely an absence.** The gate is executed on
  every change, so it has the force of a policy; documenting it stops it from
  silently eroding into "I built it once."
- **Untested paths carry real regression risk.** The clearest example is the
  hand-maintained assembly/C offset coupling in
  [[0003-asm-c-vcpu-offset-coupling]]: reordering a `struct vcpu` field
  mis-aligns the context switch with no compile error and no test to catch it —
  only step 3 (run + observe) might surface it, and only if the corruption
  happens to be observable. Reviewers must compensate by inspection.
- An automated harness becomes worthwhile when (a) portable, off-target logic
  accumulates enough to assert on, or (b) the project gains contributors who need
  a mechanical signal rather than reviewer judgement. At that point this ADR
  should be superseded.
