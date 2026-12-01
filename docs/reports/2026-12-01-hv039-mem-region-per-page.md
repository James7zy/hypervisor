# HV-039：MEM_REGION 逐页翻译 —— 切片报告

> 日期：2026-12-01。Linear [H-200](https://linear.app/jamestam/issue/H-200)。批次
> HV-Isolation-MultiArch（时间盒至 2026-12-21）。设计见
> [spec](../superpowers/specs/2026-12-01-hv039-mem-region-per-page-design.md)，用法与原理见
> [devlog](../devlog/2026-12-01-hv039-mem-region-per-page.md)。

## 交付

| commit | 内容 |
|---|---|
| `81578a8` | host 用例：跨 RAM 末尾、PA 不连续、零/半页/未对齐、arch 中途失败、io_req 窗口 |
| `afff056` | `hc_vm_mem_region()` MAP 逐页翻译 + 回滚；io_req 窗口排除；`HC_MEM_PAGE` |

- 修复前：只翻译源区间首页，按 `len` 映射连续 PA。Service VM 让区间跨过自己 RAM 末尾，
  就能把别人的物理页映射给目标 VM。
- 修复后：每页单独用调用者 Stage-2 翻译、单独映射；任一页失败就回滚已映射前缀。
  循环在 common 层，AMD/Intel 后端直接复用。

## 验证

- RED：测试提交在旧实现上 `hypercall FAIL`，跨 RAM 末尾的用例返回 `HC_OK`（缺陷复现）。
- 变异检查：去掉 io_req 窗口判断后，3 条新断言失败；恢复后通过。
- 最终提交 `afff056` 上：
  - `make host-test`：全部通过，`hypercall PASS (135 assertions)`。
  - `make test`：28 组 `ALL PASS`，rc=0。
  - `make test-linux`：`Linux XVM PASS`（boot/topology/console PASS）。
- 没有 QEMU 场景直接覆盖多页 MAP：HSM 只发单页，行为证据来自 host 用例。

## 关卡② 评审

独立评审结论 **PASS**，4 条发现均已处理：

1. 中：Service VM 的 Stage-2 映射着所有 VM 的 io_req 页（属于 EL2）。按"有映射即拥有"，
   它能把 VM i 的 io_req 页转给 VM j，VM j 可读取并伪造 VM i 的请求。旧实现同样有此洞。
   **本片修复**：源区间与 io_req 窗口相交即 `HC_EINVAL`，并补用例。
2. 低：原"arch 中途失败"用例实际在第一页失败，测不到回滚。**已改**：mock 可指定第 N 次
   调用失败，断言第二页失败时回滚第一页；补了未对齐 ipa 用例。
3. 低：逐页加锁后，两个 vCPU 并发改同一目标可能交错。HSM 今天串行发单页，不会发生；
   **记入 spec 不做项**，触发条件为出现多页 MAP 消费者。
4. 低：spec 写"只在替换已有映射时 flush"不准确，实际每页一次 VMID TLBI。**已更正**。

## 已知缺口

- Service VM 被授权的设备页仍可经 MAP 以 Normal WB 转给别的 VM：归 XL-003/ARM（H-220）。
  **已于 2026-12-01 在 XL-003/ARM 关闭**（MAP 源区间限定在调用者 RAM 内）。
- 调用者只读的页会以 RW 映射给目标：只有 `CONFIG_SVM_S2PERM` 测试 fixture 有这种页，
  随 XL-003/ARM 的授权模型处理。
- 多页 MAP 的性能（每页一次 TLBI）与并发交错：触发条件 DM-004。

## 度量

派发 subagent 1 次（关卡② 评审）；首次 gate 全绿；评审打回 0 次。

## 下一步

HV-040（H-201，CNTP 跨 VM 残留，Urgent）：按 cntv 的做法把 CNTP_CTL/CVAL 纳入 vCPU
上下文。预读结论：EL2 自用 CNTHP，物理 PPI30 未使能，guest 收不到 CNTP 中断；缺陷是
寄存器值跨 VM 残留。
