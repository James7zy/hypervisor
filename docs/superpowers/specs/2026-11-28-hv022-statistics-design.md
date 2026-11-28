# HV-022：vmexit 与中断注入统计审计

> **Status:** 设计（关卡①）。日期 2026-11-28。范围锁：单切片、一个会话。
> Linear [H-133](https://linear.app/jamestam/issue/H-133/hv-022-中断与注入路径统计审计)；
> 并入 [H-167](https://linear.app/jamestam/issue/H-167/gap-2026-10-30m11-轻量-per-vcpu-vmexit-原因计数器并入-hv-022-范畴)
> 的轻量 per-vCPU vmexit 原因计数器。

## 背景与事实

HV-023b 引入 `VCPU_BLOCKED_IO` 后，调试“vCPU 为什么退出/为什么没被调度”需要按 vCPU
看退出原因分布。H-167 只要轻量计数器（参考 xvisor `core/vmm_profiler.c` 的计数思想），
不做完整 profiler。H-133 的完整范围还包括中断速率、LR 使用、注入耗时与阈值告警；
本片先交付**可观测的计数核心**，其余记已知缺口。

现有插入点：

- `vmexit.c:handle_exit()` 按 EC 分发（WFX/HVC/SMC/SYS64/IABT/DABT/其它）。
- `vgic.c:vgic_inject_hw()` / `vgic_inject_sw()` / `vgic_inject_spi()`。
- `irq_handler.c` 的 maintenance PPI 与 kick SGI 分支。
- EL2 shell 已是表驱动的少量命令（`dm/hv_shell.c`），`printk` 不支持宽度修饰符。

## 目标

1. `struct vcpu` 在 **`io_wait` 之后**追加通用 `stats` 计数块（asm 可见前缀不动）：
   - `exits[VCPU_EXIT_COUNT]`：wfx（WFI/WFE 同 EC）/hvc/smc/sys/dabt/iabt/other；
   - `mmio`（DABT 中本地模拟 **或** 转发的次数）、`virq_hw`、`virq_sw`、`spi`、
     `maint`、`kick`。
2. `handle_exit` 每次退出按 EC 计数；DABT 本地模拟成功与 `mmio_forward()` 转发成功
   各加 `mmio`（转发路径不会返回 0，必须在 `mmio_forward` 内计数）。
3. 注入路径计数：HW/SW 注入、SPI、maintenance、kick（kick 在 NULL/OFF 守卫之后）。
4. EL2 shell 新命令 `stats`：单条 `printk` 打印固定表头宏
   `VCPU_STATS_HEADER`，再遍历 `vm[]`/`vcpu[]` 打行。
5. host 测试锁定 EC→原因映射、枚举顺序与表头字符串；QEMU shell 场景验证命令存在、
   表头与帮助项。

## 非目标

- 不做注入路径耗时/阈值告警、LR 使用高水位、`HC_VM_INTR_MONITOR` 同型 hypercall；
  记 Known gaps。
- 不做完整 profiler、不清零/重置接口、不做跨 pCPU 一致性快照；计数是采样。
- 不改变任何退出/注入行为；计数器只读旁路。

## 设计

### 计数块

```c
/* include/vcpu_stats.h */
enum vcpu_exit_reason {
    VCPU_EXIT_WFX, VCPU_EXIT_HVC, VCPU_EXIT_SMC, VCPU_EXIT_SYS,
    VCPU_EXIT_DABT, VCPU_EXIT_IABT, VCPU_EXIT_OTHER,
    VCPU_EXIT_COUNT
};

struct vcpu_stats {
    u32 exits[VCPU_EXIT_COUNT];
    u32 mmio, virq_hw, virq_sw, spi, maint, kick;
};

/* ESR_EL2.EC -> reason; pure, host-testable (0x01 WFX, 0x16 HVC, 0x17 SMC,
 * 0x18 SYS64, 0x20 IABT, 0x24 DABT, default OTHER). */
enum vcpu_exit_reason vcpu_exit_reason(u32 ec);

#define VCPU_STATS_HEADER \
    "VM VCPU WFX HVC SMC SYS DABT IABT OTHER MMIO IRQH IRQS SPI MAINT KICK"
```

`struct vcpu` 把 `struct vcpu_stats stats;` 放在 `io_wait` 之后，并加
`_Static_assert(__builtin_offsetof(struct vcpu, stats) % 4 == 0, ...)`。
计数由该字段的单一写者写：退出/vIRQ/spi 在 owner pCPU（spi 在注入方 pCPU），
shell 从任意 pCPU 用 `__atomic_load_n(..., __ATOMIC_RELAXED)` 采样；对齐 32 位的
单拷贝原子性保证不撕裂，但**不是一致快照**。

### 插入点

- `handle_exit` 顶部：`struct vcpu *v = current_vcpu();`
  `v->stats.exits[vcpu_exit_reason(ec)]++`。DABT 本地 `mmio_handle_data_abort(...)
  == 0` 时 `v->stats.mmio++`。
- `mmio_forward()`：在 `vcpu_state_step(BLOCK_IO) == 0` 之后、`vcpu_arch_put()` 之前
  `v->stats.mmio++`（转发成功不返回到 caller）。
- `vgic_inject_hw/sw`：`vcpu->stats.virq_hw/sw++`。
- `vgic_inject_spi`：`target->stats.spi++`（注入方 pCPU 写）。
- maintenance PPI：在既有 `if (cv != NULL)` 内 `cv->stats.maint++`。
- kick SGI：在 `cv == NULL || VCPU_OFF` 守卫之后 `cv->stats.kick++`（不得在守卫前
  解引用 `current_vcpu()`）。

### shell

`cmd_stats` 用**一条** `printk(VCPU_STATS_HEADER "\n")` 打表头（避免多条 printk 之间
被其它 pCPU 的输出插断），再对每个 VM/vCPU 打一行 `printk("%u ...\n", ...)`。
`printk` 无宽度修饰，多位数会让列不对齐；只保证表头与可读性。命令表项
`{ "stats", "per-vCPU exit/IRQ counters", cmd_stats }`。

### 设计模式检查

复用现有 EL2 shell 命令表（表项 = 名称/帮助/函数）与 `struct vcpu` 追加字段的
惯例；计数块是纯数据，不引入 profiler 框架、环形缓冲或新抽象。

## 验证

- host：`tests/host/vcpu_stats_test.c` 只包含 `<vcpu_stats.h>`（不碰 `vm.h` /
  arch 头），锁定枚举顺序、`VCPU_EXIT_COUNT`、`vcpu_exit_reason()` 的 EC 映射
  （0x01/0x16/0x17/0x18/0x20/0x24/其它）与 `VCPU_STATS_HEADER` 字符串；单独
  main，仿 `io_req_test` 接入 `make host-test`。
- QEMU：`tests/run_shell_test.sh` 在 `help` 之后、成功 `vm_console 1` 之前发
  `stats\r`；检查固定表头与 `help` 中的 `stats` 行。双 SVM 场景下计数非零由代码
  保证，QEMU 只断言表头，不断言 EC→桶的映射；映射由 host 测试覆盖。
- 回归：`make test` 保持 27 组（扩展既有 shell 场景的输出，不新增场景）、
  `make test-linux`、`check-arch-boundary`、x86 stub。

## 风险与已知缺口

- 计数是采样：远程 pCPU 读到的值可能滞后；不做快照/一致性。`spi` 由注入方 pCPU
  写（console RX），不是 target 的 owner pCPU；当前单写者，普通 `++` + relaxed 读
  依赖对齐 32 位单拷贝原子性。
- 未做速率（需要时间窗）、LR 使用、注入耗时、阈值告警、`HC_VM_INTR_MONITOR`；
  记后续缺口。
- 客户机 SGI 的 `vgic_sgi_drain_vcpu`/`vgic_place_sgis` 投递未计数；`IRQS` 只表示
  软件 vIRQ 注入（早期 vtimer），表头已注明。
- `WFX` 桶同时包含 WFI 与 WFE（同一 EC）。
- `printk` 无宽度修饰，多位数会让列不对齐；只保证表头与可读性。
- 计数器不改变行为，但每次退出多几条内存写；在 QEMU/真机上成本可忽略。
