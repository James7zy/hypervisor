# HSM 与 hypervisor：Stage-2 映射的记账

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

排查“Guest 能选的地址会不会走到 MAP / UNMAP”时，Guest 路径没有发现问题，但 Service VM 一侧有三处记账缺陷（读代码得出，尚未实际触发）。
Service VM 受信任，这几处属于健壮性：Service VM 里一次误用不该留下仍被别的 VM 映射、却已释放的页。

- **S1**：hsm.ko 的 `MEM_REGION` 调试接口只有一个全局页，不记它映射在哪个 VM、哪个 IPA。再次 MAP 失败、UNMAP 别处或卸载模块时，
  会释放一页仍被某个 VM 映射的内存。
- **S2**：后加载 VM 的 UNMAP / PROTECT 不检查声明的窗口，能在直通 BAR 的映射上凿洞或改属性；之后 release 整段撤销失败，解除分配后仍有页映射着。
- **S3**：直通 assign 失败后的回滚会 UNMAP 它没有映射过的段。

## 决定

- S1：记下 VM 与 IPA；已映射时拒绝再次 MAP；UNMAP 只接受记录的位置；卸载模块时若仍映射，按 memseg 的做法处理（VM 还在就不释放）。
- S2：两条独立规则，都放在通用层。UNMAP / PROTECT 与 MAP 用同一个窗口检查；与已分配直通 BAR 重叠的范围一律拒绝
  （BAR 的 GPA = HPA 可能正好落在声明的窗口里，静态 VM 也不走窗口检查，所以窗口规则挡不住）。返回 EINVAL，TEE 检查仍在最前。
- S3：回滚只撤自己做成的事：映射成功的段，以及注册成功的 MSI-X 陷入区。
- S1 的错误码：重复 MAP 为 EBUSY，UNMAP 位置不对为 EINVAL。

不做：hypervisor 校验 DM 声明的 MMIO 窗口（声明错只伤该 VM 自己，记为已知缺口）。

## 验证

S2、S3 用 host 测试；S1 用 `tests/guest/hsm_test` 在 QEMU 上验证。hsm.ko 改动要换门禁镜像（两种架构），跑 Linux 门禁与 RK3588 回归。

## 排查结论：Guest 路径

只读排查，基线 4791499d。

**Guest 能选、又会走到 MEM_REGION 的地址，只有 ivshmem 的 BAR2。**
- virtio-pci 移 BAR 时只重挂门铃。
- xHCI 等设备是陷入式的。
- 直通 BAR 由 hypervisor 在 assign 时按 GPA = HPA 映射，guest 移不动。
- DM 只对 RAM 和 ivshmem 调 SET/UNSET_MEMSEG。

**BAR2 指向下面每一种位置都会被拒：**

| 目标 | 哪一层拒 |
|---|---|
| 自己的 RAM | HSM：与 RAM 记录重叠，EBUSY，此时还没 pin；之后 `s2_map` 不覆盖已有表项 |
| vGIC / vITS / vUART | hypervisor：不在 RAM 窗口，也不在声明的 MMIO 窗口，EINVAL |
| 另一个 BAR | DM 的 `register_mem` 返回 EEXIST；之后还有 HSM 的记录检查和 `s2_map` |
| IPA 空间之外 | 窗口检查拒；兜底是 `stage2_region_op` 的 `1 << 39` 上限（x86 是 `1 << 48`） |

失败时 BAR2 不映射，访问会陷入 DM，读回全 1。

UNMAP 也打不到别人的映射：
- DM 只拿映射成功后才赋值的 `at` 去 UNMAP；
- HSM 要求 gpa 和 len 与记录完全一致；
- hypervisor 要求整段已映射。

HSM 只在 hypervisor 撤掉映射或 DESTROY 成功之后才 unpin。所以 guest 拿不到没给它的页，reclaim 之后也不留映射。

## 规则（实现）

- **窗口规则**（`hypercall.c`）：post-launched VM 的 MAP、UNMAP、PROTECT 都只能落在 RAM 窗口或声明的 PCI MMIO 窗口里。静态 VM 不受这条约束，memory-region 门禁页要映射在 VM1 的 RAM 之外。
- **直通 BAR 规则**：
  - 任何 op 只要碰到已分配直通功能的内存 BAR（含 MSI-X 页），就返回 EINVAL。
  - 不分窗口内外，也不分静态 VM 还是 post-launched VM。
  - MAP 也在拒绝之列：MSI-X 页本来就不映射，是在 MMIO 总线上陷入的。
  - 检查由 `pci_vdev.c` 的 `pci_vdev_bar_hit()` 完成，它遍历已分配功能的表 `held`。
- **顺序**：OP-TEE 客户端的 EBUSY 检查仍在最前。
- **assign 失败的回滚**：只撤这一次映射成功的 BAR 段，以及注册成功的 MSI-X 陷入区。路上挡着的 ivshmem 映射，或别的设备的陷入区，都不会被动。
- **HSM 调试页**（`hsm_main.c`）：
  - 记下这一页映射在哪个 VM、哪个 IPA。
  - 已映射时再 MAP，返回 EBUSY，页保持原样。
  - UNMAP 的不是记录的位置，返回 EINVAL。

## 锁

- 一个 VM 的分配只在它的生命周期锁下变化，MEM_REGION 也持有这把锁，所以检查与改表之间这个 VM 的 `held` 不会变化。
- `held` 表另有 `vdev_lock`，保护别的 VM 并发 assign 或 release。
- HSM 的调试页和 memseg 记录都由 `mem_lock` 保护。`mem_lock` 排在 VM 的 consumer 锁之后，DESTROY 两把锁都持有。

## 调试页的记录在各生命周期点上

| 时机 | 行为 |
|---|---|
| DESTROY 该 VM | 与它的 memseg 一起释放这一页 |
| reset | 不动：reset 保留 MEM_REGION 改过的 Stage-2（ADR-0037），这一页仍被映射 |
| 模块退出 | 用 VM_QUERY 查这个 VM。已经不存在，就释放；还在，就保留这一页，打一行 `still exists; its page … kept`，与 memseg 的做法相同 |

## 测试

- **host（`hypercall_test`）**：经 arch 钩子驱动真实的 arm64 `s2_table.c` 和 x86 `npt.c` 表，BAR 由真实的 `pci_vdev.c` 映射。覆盖的情形：
  - post-launched VM 在窗口外的 UNMAP 和 PROTECT 被拒；
  - 对直通 BAR 的整段或部分做任何 op，不论窗口内外、静态 VM 还是 post-launched VM，都被拒；之后 release 不留下映射的页；
  - assign 失败只撤自己映射的范围，挡路的 ivshmem 映射保留；
  - DM 自己的编辑（RAM、ivshmem、门禁页、npt0 的 RAM 编辑）仍然允许。
- **host（`pci_vdev_test`）**：第二个 BAR 段被拒时只撤第一个；第二个 MSI-X 区被拒时只注销第一个。
- **原有断言改成新行为的期望**（这些改动在修复提交里）：OP-TEE 情形下两个窗口之外的 UNMAP，以及回滚日志、release 计数。
- **QEMU（双 Linux 门禁）**：`hsm_test` 新增 `mem-remap`、`mem-other`、`mem-churn` 三个子命令。门禁检查：VM1 映射着这一页期间，第二次 MAP（EBUSY）和对别处的 UNMAP（EINVAL）既不改写这一页，也不释放它。
- **结果**：
  - 修复前，`hypercall_test` 有 3 条断言失败；修复后 `make host-test` 通过；
  - hsm.ko 在 arm64 和 x86 上都编过；
  - 静态检查和各项构建都通过（`green/`）。

### 门禁、上板与评审

- 修复前（旧 hsm.ko 配新的 `hsm_test`）三个步骤都失败：`mem-other` 能撤掉别人的页，重复 MAP 不被拒绝，VM1 随后读那一页得到 0 而不是写入的
  `0x22222222`。这说明页已释放并被重新使用；没有直接读到 VM0 自己写的图案。
- D，新镜像（arm64 `5faaa88c`，x86 `aac1c0ca`，只换 `hsm.ko` 与 `hsm_test`）：`make test`（63 行 `ALL PASS`）、`make test-linux` ×2、
  `make test-x86`、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`，全部通过。
- 首次跑 `make test-linux` 时测试脚本自己有错：`mem-remap` 按预期被拒、返回非零，脚本当成失败。上面两次通过用的是改正后的脚本，改动已并入测试提交。
- 门禁之后只补了 host 测试与注释，hypervisor 与 hsm.ko 的二进制逐字节不变。
- RK3588（1 次上电）：Linux 回归通过，直通网卡正常。
- 独立评审：PASS，没有合法调用会被新规则拒绝；指出的测试缺口（从下方跨入 BAR、别的 VM 的同一地址、MAP 覆盖 BAR、64 位 / IO / 大小为 0 的 BAR）已补，对应的变异都被抓到。

## 已知缺口

1. **hypervisor 不校验 DM 声明的 MMIO 窗口**（S4）。它不查窗口是否与 RAM、vGIC、vITS、vUART、VPCI ECAM 重叠，也不查 IPA 上限。窗口一旦声明错，MAP 可以盖住陷入式窗口，但只伤这个 VM 自己。
   2026-12-28 补：接受，DM 本来就能改写这个 VM 的全部 RAM，见[缺口裁定](2026-12-28-hypercall-gaps.md)。
2. **模块退出时静态 VM 的调试页会泄漏。** 静态 VM 不会被 destroy，所以这一页一直保留，直到重启。这是有意为之：一页泄漏，好过释放一页仍被映射的内存。
3. **MAP 回滚失败的路径**（S5）。hypervisor 回滚失败时只打日志，返回码与干净的失败一样是 EINVAL，HSM 于是 unpin 全部页，而这次已映射的前缀其实还在。现在这条路径不可达：被撤的前缀正好是完整的段，不会拆块，所以 `s2_unmap` 不会 ENOMEM。将来改切段方式时要重新检查。
   2026-12-28 补：重查过，仍不可达，不改（[拆块 spec](2026-12-28-stage2-live-split.md)）。
