# QEMU 11.1.4 的 amd-iommu 事件日志：和 9.2.4 的差异，以及门禁迁移前要修的两处

**结论**：

- QEMU 11.1.4 的 amd-iommu 对任何一层页表缺项都记 IO_PAGE_FAULT，9.2.4 对下一层缺项不记。拦截本身两版都一样：DMA 被挡住，没有隔离差异。
- 11.1.4 记下的事件有两处是错的：地址总是 0，请求者 ID 丢了总线号。两处在 9.2.4 的代码里也有，只是 9.2.4 很少记事件，所以没暴露出来。
- 后果：`make test-x86-dm`（SVM）在 11.1.4 上 **故意失败** 在 `iommu_budget_ok`。D 的门禁 QEMU 升到 11.1.4 之前，要先修这两处。

调查过程见 [按请求者节流的报告](../reports/2026-12-24-iommu-fault-throttle.md) 和 `hv-artifacts/rk3588-gates/sdma/red/scope.md`。
下面的行号：9.2.4 取自 `hv-artifacts/sdump/sdma-src/9.2.4/amd_iommu.c`，11.1.4 取自打过 CI 补丁的 `sdump/sdma-src/amd_iommu-11.1.4-ci.c`。

## 1. 每一层缺项都记 IO_PAGE_FAULT

- 9.2.4 的 `amdvi_page_walk`（`:926` 起）只在当前一层的 PTE 不存在时调 `amdvi_page_fault`（`:949`）；往下一层读到 0 时直接返回，权限为 NONE，访问被挡住但 **不记事件**。
  我们的 domain 里没有映射的地址正好走这条路，所以门禁的越界探针在 9.2.4 上一条记录都没有。
- 11.1.4 换成 `fetch_pte`，任何一层不存在或权限不符都经 `:1931-1935` 调 `amdvi_page_fault`。
- 11.1.4 每拦 4 字节记一个事件：一次 4 KB 的 edu 越界读产生 1024 个事件。
- **以下关于 AMD IOMMU 规范的说法来自记忆，本片没有查规范原文（AMD 文档 48882）**：
  - DTE 有效、TV=1、PTE 不存在时，除非 DTE 的 SE/SA 抑制，硬件就记 IO_PAGE_FAULT。照这个说法，11.1.4 是对的，9.2.4 不记是旧版的缺陷。
  - 真实硬件按事务（TLP）记事件，不会按 4 字节记。
  - 事件日志满时，溢出位应与 EventIntEn 无关；11.1.4 只在 EventIntEn 打开时才置溢出位。

## 2. 事件里的地址变成 0

```c
/* amd_iommu-11.1.4-ci.c :322、:344；9.2.4 :228 相同 */
uint64_t mask = MAKE_64BIT_MASK(start, length);   /* start = 64, length = 64 */
amdvi_setevent_bits(evt, addr, 64, 64);
```

- `amdvi_encode_event` 写地址时 `start` 是 64，掩码 `MAKE_64BIT_MASK(64, 64)` 左移了 64 位，这是 C 的未定义行为。
- 在本地用同一版本的 gcc 13.3 复现过：`-O0` 时得到 `0x41000000`，`-O2`（QEMU 的构建方式）时得到 0。
- hypervisor 的 `amdvi_event_decode` 从事件的第 2、3 个 dword 取地址，`tests/host/amdvi_test.c` 测过，所以日志里的 `read 0x0` 是 QEMU 写错了。
- 可能的修法：掩码用 `bitpos`（`start % 64`），不用 `start`。**这一点没有构建验证过。**

## 3. 请求者 ID 丢了总线号

- `amdvi_page_fault(as->iommu_state, as->devfn, addr, perms)`：11.1.4 `:1934`，9.2.4 `:949`。传进去的只有 devfn，没有总线号。
- 根端口后面的 edu 1:0.0 因此被报成 `dev 0x0`。hypervisor 从没分配过 0x0，所以记成 `(unassigned)`。
- 这和 [2026-12-16 的过时总线号问题](2026-12-16-qemu-amdvi-stale-bus-num.md) 不是同一个 bug：那个是翻译时用错地址空间，11.1.4 已经修了（`:1961` 用 bus 号拼 devid）；这个只是事件里写错。

## 4. 对门禁的影响

| 场景（svm，QEMU 11.1.4） | 结果 | 证据 |
|---|---|---|
| `make test-x86` | 通过：13 PASS，加上设计如此的 `VM1 arch init failed` BUG 行，7 parked；8 条 `amdvi_page_fault` trace，对应 8 行 IOMMU | `rk3588-gates/sdma/gate/q11-dev-x86-svm.log`（develop `ab89b231`） |
| `make test-x86-linux` | 通过：`x86 Linux PASS (SVM)` | `gate/q11-dev-xlin-svm.log`（develop `ab89b231`） |
| `make test-x86-dm`，develop | 失败：edu 0x30 用光了全局额度 | `red/q11-svm.log` |
| `make test-x86-dm`，按请求者节流之后 | **故意失败**：edu 0x30 自己的 8 条不再妨碍别人，但根端口下 edu 的 8 条被报成 `dev 0x0 (unassigned)`，用光了共用的“从未分配”额度 | `green2/smoke-q11-svm.log` |

- 最后一行是正确的结果：共用额度确实用光了，此后任何从未分配过的请求者的故障都看不到。门禁不应该为了 11.1.4 放宽这项检查。
- `make test-x86` 和 `test-x86-linux` 的两行是在 develop 上跑的，不是在节流修复之后。
- CI 用 11.1.4，但 CI 不跑 `test-x86-dm`，所以 CI 不受影响。CI 补丁（`.github/patches/qemu-11.1.4-x86.patch`）本片没有改。

## 5. D 的门禁迁移到 11.1.4 之前要做的

1. 修事件地址：第 2 节的掩码移位。
2. 修事件里的请求者 ID：`amdvi_page_fault` 要带上总线号，就像 `:1961` 的翻译路径那样。
3. 两处修复进 CI 补丁和 D 的构建，然后在 11.1.4 上重跑 `make test-x86-dm`（svm），确认 `dev 0x0 (unassigned)` 消失，并且记录里的地址是 0x41000000。
4. virqrace 补丁在 11.1.4 上不需要：`svm_helper.c` 已经改用原子的 `cpu_set_interrupt` / `cpu_reset_interrupt`。

> 2026-12-27 补：第 1、2 步已做，进的是 D 的构建（`remote-gate/amdvi-fault-bus.patch`），CI 补丁没改（CI 不跑 `test-x86-dm`）。D 从这天起用 11.1.4，见[门禁换成 11.1.4](2026-12-27-qemu-11-gate-switch.md)。
