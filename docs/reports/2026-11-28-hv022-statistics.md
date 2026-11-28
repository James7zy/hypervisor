# HV-022 vmexit 与中断注入统计：切片报告

> 日期：2026-11-28。分支 `feature/hv022-statistics`，合入 `dev`。
> Linear [H-133](https://linear.app/jamestam/issue/H-133/hv-022-中断与注入路径统计审计)；
> 并入 [H-167](https://linear.app/jamestam/issue/H-167/gap-2026-10-30m11-轻量-per-vcpu-vmexit-原因计数器并入-hv-022-范畴)。
> 设计：[spec](../superpowers/specs/2026-11-28-hv022-statistics-design.md)；
> 计划：[plan](../superpowers/plans/2026-11-28-hv022-statistics.md)。

## 交付

- **提交**
  - `01ab3b5`（唯一 test）：`stats` 表头/枚举/EC 映射的 host 测试、shell 场景期望、
    转发 MMIO 计数断言；RED。
  - `8739e66`（GREEN）：生产实现。
  - 本 doc 提交：spec/plan/report/devlog。
- **计数**：`struct vcpu` 在 `io_wait` 后追加 `struct vcpu_stats`：
  - `exits[7]`：WFX/HVC/SMC/SYS/DABT/IABT/OTHER；
  - `mmio`（本地模拟 **或** 转发）、`virq_hw`、`virq_sw`、`spi`、`maint`、`kick`。
- **插入点**：`handle_exit` 顶部按 EC 计数（所有同步退出在 park/unwind 前）；本地
  MMIO 成功在 `vmexit.c` 计 `mmio`，转发成功在 `mmio_forward()` 内计 `mmio`；
  `vgic_inject_hw/sw`、`vgic_inject_spi`、maintenance、kick（在 NULL/OFF 守卫之后）。
- **EL2 shell `stats`**：一条 `printk` 打固定表头，每个 VM/vCPU 一行；计数用 relaxed
  采样，不作为行为依据。`help` 列出该命令。

## 关卡①（架构师）

结论 **APPROVE_WITH_CHANGES**。三个阻塞项已修：

1. 转发路径不会返回 0，`mmio` 必须在 `mmio_forward()` 内计数；host
   `data_abort_test` 断言转发后 `stats.mmio == 1`。
2. `hypervisor/Makefile` 的 `hv-objs` 增加 `common/vm/vcpu_stats.o`，否则 hypervisor
   与 x86 stub 链接缺符号。
3. kick 计数放在 `cv == NULL || VCPU_OFF` 守卫之后（守卫前解引用会 EL2 NULL deref）；
   maintenance 计数在既有 `cv != NULL` 内。

非阻塞项也已落：`stats` 追加在 `io_wait` 之后（asm 偏移不变）并加 4 字节对齐断言；
表头改为单条 `printk(VCPU_STATS_HEADER)`，host 测试断言同一字符串；EC→原因抽成
纯函数 `vcpu_exit_reason()` 供 host 测试；`WFI` 改名 `WFX`（WFI/WFE 同 EC）；shell
测试的 `stats` 放在成功 `vm_console 1` 之前。

## 门禁（待验 commit 8739e66）

- `make host-test` exit 0：`vcpu_stats PASS (22 assertions)`、`data_abort_test`
  全过（含转发 `mmio == 1`）、`hypercall PASS (85)` 等。
- `make test` exit 0：**27 组 ALL PASS**；`PASS: 'stats	per-vCPU exit/IRQ counters'`、
  `PASS: 'VM VCPU WFX HVC SMC SYS DABT IABT OTHER MMIO IRQH IRQS SPI MAINT KICK'`；
  唯一 FAIL 是既有的 `pause_fault` 预期受控红。
- `make test-linux` exit 0：`Linux XVM PASS`。
- `check-arch-boundary` PASS；x86 stub、check-offsets 随 `make test` 通过。

## 关卡②（独立测试专家）

在待验 commit `8739e66` 上独立复跑，结论 **APPROVE_WITH_FINDINGS**（无阻塞）：

- `make host-test` exit 0：`vcpu_stats PASS (22)`、`data_abort_test: 875 assertions,
  0 failures`（含转发 `mmio == 1`）、`hypercall PASS (85)`。
- `make test` exit 0：27 组 ALL PASS；`stats` 帮助项与表头 PASS；check-offsets 通过；
  唯一 FAIL 是 `pause_fault` 预期受控红，随后由 `PASS: rejected PAUSE failed the
  oracle` 确认。
- `make test-linux` exit 0：`Linux XVM PASS`。
- `check-arch-boundary` PASS；独立强制重建 x86 stub（`BUILD_DIR=build/test-x86-verify`）
  编译 `vcpu_stats.o` 并链接成功。
- 逐项核对：所有同步退出在 `handle_exit` 顶部计数；转发 MMIO 只在
  `data_abort_mmio.c` 计一次、本地成功在 `vmexit.c` 计一次；停车 DABT 计 dabt 不
  计 mmio；kick 在 NULL/OFF 守卫之后、maint 在 `cv != NULL` 内；struct 追加不改变
  asm 偏移。

非阻塞发现：

1. QEMU 只证明命令/帮助/表头；退出桶、本地 MMIO、virq、spi、maint、kick 的运行时
   数值没有自动断言，靠代码审查；EC 映射由 host 测试锁定。
2. `spi` 在本地/OFF 交付分支之前无条件自增，统计的是注入调用而非成功交付，且写在
   `spi_lock` 之前；当前依赖单注入 pCPU（PL011 IRQ 亲和）才是单写者。
3. `kick` 统计所有跨核 kick SGI（含调度/暂停 kick），不只是 vIRQ kick。

## 已知缺口 / 风险

- 计数是采样：远程 pCPU 读到的值可能滞后，不做一致快照；`spi` 由注入方 pCPU 写。
- 未做中断速率（时间窗）、LR 使用高水位、注入路径耗时、阈值告警、
  `HC_VM_INTR_MONITOR` 同型 hypercall。
- 客户机 SGI 的 `vgic_sgi_drain_vcpu`/`vgic_place_sgis` 投递未计数；`IRQS` 只表示
  软件 vIRQ 注入（早期 vtimer）。
- `WFX` 桶同时包含 WFI 与 WFE。
- `printk` 无宽度修饰，多位数会让列不对齐；只保证表头与可读性。
- 运行时计数值没有自动断言（QEMU 只查表头/帮助）；`spi` 计注入尝试、依赖单注入
  pCPU；`kick` 含调度/暂停 kick。

## 下一步

H2 剩余 HV-018（underflow/disable maintenance）与 HV-019（PTDEV）；S1 的 HSM-001
被 guest 内核 `CONFIG_MODULES=n` 阻塞，需单独的内核重建前置切片（见 H-111 评论）。
