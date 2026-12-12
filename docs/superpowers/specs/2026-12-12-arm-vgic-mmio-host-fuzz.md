# ARM vGIC：GICD/GICR 在 host 上 ASan/UBSan 下随机访问

日期：2026-12-12 · 架构：ARM64 · 范围：`tests/host/vgic_mmio_test.c`（新）、`tests/host/arch/percpu.h`、`Makefile`

## 背景与决定

[vGIC MMIO 随机访问](2026-12-12-arm-vgic-mmio-fuzz.md)在 QEMU 里跑，抓不到 hypervisor 内部的静默越界写：实测把 GICR 帧号
上界从 `VCPUS_PER_VM` 放宽到 `NR_CPUS`，帧 2、3 的写越过 `vgicr[]`，用例仍 PASS。`vgic_v3_mmio.c` 此前在 host 上没有测试。

决定（2026-12-12）：给它搭 host 测试骨架，在 ASan/UBSan 下随机访问。vGIC 其余部分（`vgic.c`、物理 GIC、调度器、vITS）
打桩，每个桩检查参数。只加测试，hypervisor 不改；打出问题再另开修复切片。进展记在 epic HV-3。时间盒半天。

## 设计

- 两个 VM、各两个 vCPU，pCPU 0-1、2-3。`tests/host/arch/percpu.h` 原来总返回 NULL；改为读弱符号 `host_this_percpu`，
  定义了它的测试才有「当前 vCPU」，其余测试行为不变。
- 40 万步，xorshift 固定种子。每步换一个 pCPU 作当前（处理函数按当前 vCPU 的 VM 取状态）；访问宽度 1/2/4/8 字节；
  四分之三打 GICD（一半在前 4 KB 寄存器区，四分之一在 IROUTER，其余 64 KB 任意；写的值一半只留 Aff0 低 2 位和 IRM，
  否则随机 64 位路由几乎从不指向 vCPU1），四分之一打 GICR（八分之一在全部 `NR_CPUS` 帧里选，约十六分之一超出 VM 的
  vCPU 数；一半落在 RD 页前 0x80 或 SGI 页前 0xC10 的寄存器区，其余帧内任意）；读写各半。
- 另外：十六分之一的步改某个 vCPU 的状态（OFF/RUNNABLE/RUNNING/BLOCKED…）和待处理 SGI，走到 kick、flush、wake；
  每 65536 步左右重置一个 VM 的 vGIC；`vgicv3_irq_enabled` 用越界参数调用（它自己判界）；
  两条直通 SPI（VM1 40→72，VM0 41→73），走到物理侧。
- 桩检查：INTID 在 SPI 范围（`vgic_spi_clear` 按位图范围 < 1024：ICPENDR0 会清 0..31，这些位从不置）、vCPU 指针是
  `vm[].vcpu[]` 之一、pCPU < `NR_CPUS`、`vgic_activate` 的 base 按 32 对齐。`vgic_lr_clear_vcpu` 桩随机报回最多 3 条完成的
  电平线，`post.done[]` 的下标由 UBSan 盯着。`vgic_flush` 只许对当前 vCPU（它写本 pCPU 的 LR）。
- 设计模式：沿用 host 测试的桩函数写法（`vits_test`），不新增结构。

## 验证

- `make host-test` 通过；vgic_mmio_test 约 0.08 s，桩被调用 206315 次，其中 kick 17904 次、wake 27 次。
- 变异（每次只改一处 `vgic_v3_mmio.c`，去掉直接检查帧 2 的那条断言，只看随机阶段）：
  - GICR 帧号上界放宽到 `NR_CPUS`（QEMU 用例漏掉的那一处）→ UBSan：`vgicr[3]` 越界，FAIL；
  - GICD IGROUPR 读窗口多一个字 → UBSan：`igroupr[32]`，FAIL；写窗口同样 FAIL；
  - IPRIORITYR 读窗口多一个字 → UBSan：`ipriorityr[256]`，FAIL；
  - IROUTER 的 `idx < 988U` 放宽：等价变异（窗口 `VGICD_IROUTER_END` 已止于 987），PASS；
  - `vgicd_spi_target` 的 `>=` 改成 `>`（Aff0 = 2 落到 vCPU2）→ UBSan，FAIL；
  - GICR ISENABLER0 给 `gic_ppi_set_enable` 的 pCPU 加 2 → 桩判 pCPU 越界，FAIL。
- 关卡② 评审另试了十来个变异（GICR IPRIORITYR 读窗口、ICFGR 写窗口、ISPENDR 字 0、`lr_clear` 调两次等），都 FAIL。
- 搭骨架时桩的判据写错过两次（`vgic_activate` 的 base 也接 SPI 字；`vgic_spi_clear` 接 0..31），都核对调用方后改了桩，
  不是 hypervisor 的问题。

## 不做

- `vgic.c`（LR 放置、flush、pending 集合）不在这个骨架里，桩代替；它的纯逻辑部分由 `vgic_lr_place_test` 覆盖。
- 单线程，不测并发与锁顺序。
- 越界一个元素、经指针写、仍在 `struct vm` 之内的，看不见：IPRIORITYR 写窗口多一个字时 `prio_write(&ipriorityr[256])`
  只构成「末尾后一个」的地址，UBSan 放过，写落进同一对象里的 `icfgr[0]`；`-fsanitize=bounds-strict` 也不报。要抓得在每步
  后对比各寄存器自己的存储，代码多，暂不做。
- 语义类问题（ISACTIVER 只对本帧/本路由生效、GICD IPRIORITYR 的 SGI/PPI 字）不越界，这里看不出。
