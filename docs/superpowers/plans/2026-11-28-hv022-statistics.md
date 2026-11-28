# HV-022 实施计划：vmexit 与中断注入统计

> 设计见 [spec](2026-11-28-hv022-statistics-design.md)。分支
> `feature/hv022-statistics`，合入 `dev`。提交顺序：test（RED）→ feat（GREEN）→
> docs（spec/plan/report/devlog，合为 1 个 doc 提交）。

## 任务 1：测试先落（RED）

**文件**
- `hypervisor/include/vcpu_stats.h`（新）：枚举、`struct vcpu_stats`、
  `vcpu_exit_reason()` 声明、`VCPU_STATS_HEADER` 宏。
- `tests/host/vcpu_stats_test.c`（新）：枚举顺序、EC 映射、表头字符串；只包含
  `<vcpu_stats.h>`，不碰 arch 头；单独 main。
- `Makefile`：新增 `HOST_VCPU_STATS_SRCS := tests/host/vcpu_stats_test.c
  hypervisor/common/vm/vcpu_stats.c` 与 `build/host/vcpu_stats_test`，加入
  `host-test` 的构建/执行列表。
- `tests/run_shell_test.sh`：在 `help` 之后、成功 `vm_console 1` 之前发
  `stats\r`；期望新增 `stats` 帮助项与固定表头；`help` 期望表同步。
- `hypervisor/include/vm.h`：`struct vcpu` 在 `io_wait` 之后追加
  `struct vcpu_stats stats;`，加 4 字节对齐静态断言。
- `tests/host/data_abort_test.c`：转发成功后断言 `tvcpu.stats.mmio == 1`
  （RED 时计数未实现）。

**步骤**
1. 定义枚举（`VCPU_EXIT_WFX` 起）、`struct vcpu_stats`、`VCPU_STATS_HEADER`。
2. host 测试：断言每个枚举值/`VCPU_EXIT_COUNT`；`vcpu_exit_reason(0x01/0x16/
   0x17/0x18/0x20/0x24/0x99)` 的返回值；表头字符串逐 token 匹配。
3. shell 场景：`stats` 输出表头 `VCPU_STATS_HEADER`；`help` 列出
   `stats	per-vCPU exit/IRQ counters`。
4. `make host-test` 预期 RED（`vcpu_exit_reason`/`vcpu_stats.c` 未实现，
   data_abort 的 `mmio` 断言失败）。
5. 提交：`[tests][test] stats: cover per-vCPU exit and injection counters`。

## 任务 2：实现（GREEN）

**文件与改动**
- `hypervisor/common/vm/vcpu_stats.c`（新）：`vcpu_exit_reason()`（EC 数值映射，
  `default` → OTHER）。
- `hypervisor/Makefile`：`hv-objs` 增加 `common/vm/vcpu_stats.o`（否则 hypervisor
  与 x86 stub 链接缺符号）。
- `hypervisor/arch/arm64/vmexit/vmexit.c`：`handle_exit` 开头
  `v = current_vcpu(); v->stats.exits[vcpu_exit_reason(ec)]++`；DABT 本地
  `mmio_handle_data_abort(...) == 0` 时 `v->stats.mmio++`。
- `hypervisor/arch/arm64/vmexit/data_abort_mmio.c`：`mmio_forward()` 在
  `vcpu_state_step(BLOCK_IO) == 0` 之后、`vcpu_arch_put()` 之前 `v->stats.mmio++`。
- `hypervisor/arch/arm64/vgic/vgic.c`：`vgic_inject_hw/sw` 加 `virq_hw/sw`；
  `vgic_inject_spi` 加 `target->stats.spi`（注入方 pCPU）。
- `hypervisor/arch/arm64/irq/irq_handler.c`：maintenance 在既有 `if (cv != NULL)`
  内 `cv->stats.maint++`；kick 在 `cv == NULL || VCPU_OFF` 守卫之后
  `cv->stats.kick++`（守卫前不得解引用 `current_vcpu()`）。
- `hypervisor/dm/hv_shell.c`：命令表加 `stats`；`cmd_stats` 用
  `printk(VCPU_STATS_HEADER "\n")` 打表头，再逐行 `printk("%u ...\n")`，计数用
  `__atomic_load_n(..., __ATOMIC_RELAXED)`。
- `Makefile`：`HOST_VCPU_STATS` 目标与 `host-test` 聚合（测试提交已加，如无需改）。

**验证**
- `make host-test` 全 PASS（新用例）。
- `make test` exit 0：27 组 ALL PASS；shell 场景新增 `stats` 表头与帮助项。
- `make test-linux` `Linux XVM PASS`。
- `check-arch-boundary` PASS；x86 stub 通过。
- 提交：`[kernel][feat] stats: count vmexits and interrupt injections per vCPU`。

## 任务 3：独立验证

- 派测试专家 subagent 在待验 commit 上独立跑 host-test、make test、make test-linux、
  boundary；核对 `stats` 表头/帮助项、计数插入点无行为改变、arch 边界；
  假阳性分析：表头存在不等于计数正确；host 测试锁定枚举/标签。
- 关卡②：架构师 review；不通过修复后复验（2-strike）。

## 任务 4：文档与收尾

- `docs/reports/2026-11-28-hv022-statistics.md`：commit、门禁原文、独立复核、
  已知缺口（速率/LR/耗时/阈值/HC_VM_INTR_MONITOR）。
- `docs/devlog/2026-11-28-hv022-statistics.md`：`stats` 用法、计数定义、采样语义。
- 提交：`[docs][docs] hv022: design, plan, report and devlog`。
- 合入：`git rebase dev` → `git merge --ff-only` 到 `dev`，删除分支。
- Linear：H-133 评论证据（核心计数已交付，耗时/阈值/LR 记缺口，保持 In Progress 或
  按范围关闭并写清剩余）；H-167 关闭（并入本片）。

## 完成判据

- `make host-test`、`make test`、`make test-linux` 全绿；
- `stats` 在 EL2 shell 可见且表头/帮助项正确；
- 独立测试专家复核通过；
- spec/plan/report/devlog 齐全，Linear 已同步。
