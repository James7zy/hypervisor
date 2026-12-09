# HV-046/通用：共享页表页池与每 VM 映射登记 —— 切片报告

> 日期：2026-12-02。Linear [H-217](https://linear.app/jamestam/issue/H-217)（父票 HV-046 / H-209，批次 HV-Dynamic-VM）。
> 设计见 [spec](../superpowers/specs/2026-12-02-hv046-common-pgpool-design.md)，原理见 [devlog](../devlog/2026-12-02-hv046-common-pgpool.md)。

## 交付

| commit | 内容 |
|---|---|
| `95a0a26` | host `pgpool_test`（容量、初始化、清零、耗尽、计数、复用、坏释放）、`vm_memmap_test`（增删改查、合并 / 桥接、切分、表满时的合并路径与切分计数）；既有 Stage-2 测试改用新名字 |
| `be5e58c` | `include/pgpool.h` + `common/mm/pgpool.c`（自 `s2_table.c` 搬出，加计数与重复释放保护，容量可配、默认 256 页）；`include/vm_memmap.h` + `common/vm/vm_memmap.c`；arm64 改名；`hypervisor/Makefile` |

## 验证

- RED（测试提交，旧实现）：`pgpool_test` 无法构建（`common/mm/pgpool.c` 不存在）。
- 提交前：`make host-test` 全绿、`make test-x86-stub` 通过、`make test-qemu-s2perm` ALL PASS。
- 全量 gate 跑在 `cca8713`（评审前的实现提交，`build/test-*` 清空后从零构建）：`make host-test` 全绿；`make test` 30 个 ALL PASS + arch boundary PASS，
  唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）；`make test-linux` 连跑 3 次 `Linux XVM PASS`（hvc0 回显、
  `tx 12 rx 12`；请求数 124 / 122 / 122，DM 与 HSM 每次相等——印证了 DM-007 放宽“恰好 N 个请求”的理由）。
- 最终提交与 `cca8713` 的差别只有 `pgpool.h` 的注释与 host 测试新增断言；最终提交上 `make host-test`：全绿（`vm_memmap_test` 178 项）。

## 关卡②（`REVIEW.md`，R3：页池承载 Stage-2 表页）

结论 changes requested（1 major，代码无缺陷）：

1. **major** 映射登记的测试没钉住三条新分支：评审的变异体（表满时一律 -2、表满时向前合并丢 gpa、合并只做一次、
   切分计数漏掉末端切口——最后一个会在 EL2 里越界写 `r[MAX]`）全都还能通过。**已补**：桥接合并、表满时两向
   合并、`MAX-1` 与 `MAX` 时的切分计数；四个变异体现在都失败（M5 被栈保护抓到）。
2. minor：注释与提交正文说映像预算 2 MB，实为 1.5 MB（`0x40080000` 起）。**已改**（注释写明上限约 330 页）。
3. minor：表满时 protect 按切分前计数，可能保守拒绝。与头文件契约一致，**写进 spec 交给 HV-045**。
4. minor：ADR-0025 仍写页池在 `arch/arm64/mmu/`、64 页。**已加修订注**。
5. nit：测试注释 “merges backwards” 实为向前合并。**已改**。

审查确认：页池搬迁忠实（初始化校验、首次适配、分配清零、拒收外来 / 未对齐 / 越界指针）；计数只在位翻转时变；
登记经约 80 万次随机操作的模糊测试（`VM_MEMMAP_MAX` 取 3 / 5 / 64，按页参考模型）无一违例：有序、不相交、对齐、
完全合并、查表与模型一致、失败不改动；溢出处理正确；arch 边界检查通过；SVM 配置实测剩余约 312 KB。

## 已知缺口

- 页池仍在 EL2 映像里（上限约 330 页）；移出映像的触发条件见 `pgpool.h` 的 ponytail。
- 登记尚未接入（HV-045/通用）。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（1 major + 3 minor + 1 nit，全部处理）；gate 修复 0 次；Linux gate 3/3。
