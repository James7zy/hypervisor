# x86：直通 MSI-X 的每个向量各自跟随 guest 的 CPU 亲和性

状态：完成（结果见文末）。Jira：HV-4（I/O 模拟与直通）。

## 背景

- 上一片（[x86-pt-msi-move](2026-12-22-x86-pt-msi-move.md)）在 gate 里验证了直通 edu 的 **MSI** 会随 guest 的亲和性迁移：
  - 迁移路径是 `msi_write` → `ptdev_msi_set`，IRTE 每次都会重新绑定；
  - hypervisor trace 里，每次迁移呈 1/3 分布。
- MSI-X 走另一条路径：guest 写设备 MSI-X 表项（地址、数据、vector control）时，由 `pci_vdev.c` 拦截表的 BAR 访问。
  这条路径的迁移从来没有测过。下面这些情况都可能和 MSI 不一样：
  - 每个向量各占一个 IRTE；
  - 屏蔽状态下改写表项，再取消屏蔽；
  - Linux 的 `msi_set_affinity` 在 MSI-X 上的写入顺序（先屏蔽、写表项、再取消屏蔽，或者直接写）。
- 现有 gate：test-x86-dm 的 MSI-X real-time VM2 用 `--pt 0x38`（e1000e），驱动 `e1000e_msix.ko` 有 5 个向量。
  现在已经验证了每个向量各自送达，以及向量 2 屏蔽后挂进 PBA、取消屏蔽后送达。

## 设计

1. **gate**：在 MSI-X 的 real-time VM2 上（vCPU 和 pCPU 的对应关系由 RED 确认），挑两个向量，分别迁到 vCPU0 和 vCPU1，各触发 3 次。
   - hypervisor trace 必须按迁移分开计数，用上一片的 `edu_move_traced` 那套方法；
   - 两个向量要能各自迁移：一个在 vCPU0 上时，另一个在 vCPU1 上；
   - 然后让 CPU1 下线再上线，检查中断仍然送达；
   - e1000e_msix.ko 怎样逐个触发向量，以 RED 看到的为准。
2. **hypervisor**：先由 RED 在 develop 上测出实际表现。
   - 如果正确，这一片就只补测试；
   - 如果有缺陷（比如表项改写后没有重新绑定、只在取消屏蔽时绑定、绑定到第一个向量的 pCPU），在现有的 MSI-X 表拦截里补上重新绑定，做法和 MSI 一致。
3. **不做**：
   - VT-d posted；
   - lowest-priority；
   - guest 的 MSI-X 表改用 64 位写的情况。现有拦截按 dword 处理，这一点不变。

## 设计模式

- 复用：MSI 的重新绑定路径，`ptdev_msi_set` 加 IOMMU 后端，后者是 Adapter 形态；trace 计数沿用上一片的 helper。
- 放弃：不新建 MSI-X 专用的抽象。

## 验证

- **RED**：在 develop 上，svm 和 vmx 各跑一份结果；如果全部通过，这一片就只补测试。
- **关卡②**：如果只改测试，按上一片的缩减 gate 做；如果有 feat，跑常规 8 项。

## RED 修正（2026-12-22）

- **本片只补测试**：develop 已经能按向量逐个重新绑定，hypervisor 不用改。测试提交是 22137d5c，只改了 `tests/run_x86_dm_test.py`。
- **现有路径**：表的访问走 `msix_mmio` → `msix_dword` → `msix_sync`，逐个 dword 处理，在 `vdev_lock` 下进行。
  - 屏蔽状态下写表项，只更新影子副本；
  - 取消屏蔽时，或在非屏蔽状态下写表项时，调用 `ptdev_msi_set(idx = 表索引)`；
  - 从这里往下和 MSI 共用同一份代码：每个向量一个 slot、一个 IRTE。
  
  Linux 改亲和性的顺序是：屏蔽 → 写地址低位 → 写地址高位 → 写数据 → 取消屏蔽。所以重新绑定只在取消屏蔽时发生一次，用的是完整的新消息。
- **触发方式**：`e1000e_msix.ko` 只在 probe 时触发向量。gate 改为从用户态经 `/resource_peek` 写 BAR0 的 IMS/ICS 来逐个触发。
  这段放在 base64 写进 `/tmp/mr` 的小脚本里，因为 busybox ash 一条命令最长 1024 字节。不需要换模块，也不需要换镜像。
- **计数是一个范围**：QEMU 的 e1000e 在节流定时器到期时会把已触发的向量再发一遍（EITR 最小值 500），所以每次触发会产生 2 条消息，guest 有可能把两条合并成一次计数。
  因此断言用 3–6 的范围，同时要求：每个 pCPU 上恰好只有一个 host vector；两个向量的 host vector 不同；交换后每个向量保持自己的 host vector。
- **变异体**：
  - `stale-target`：重新绑定时 IRTE 仍沿用第一次的目标。只有 hypervisor trace 能杀掉它。
  - `first-unmask-only`：只在第一次取消屏蔽时绑定。guest 计数就能杀掉它。
  
  两个变异体在 svm 和 vmx 上都被杀掉。

## 结果

- **提交**：
    - RED 测试 `22137d5c`。
    - 最终 test `6b83237e`（12-22 05:09），折入了审查的自检 nit。相对 `22137d5c` 只改了 `self_test()`（+2/−1）；相对 develop 只改 `tests/run_x86_dm_test.py`（+98/−3）。
    - 没有 feat：develop 本来就是对的，见上面“RED 修正”。
- **日志**：`hv-artifacts/rk3588-gates/msixmove/`（`red/`、`gate/`）。
- **RED**（`red/`）：
    - 路径、Linux 的写入顺序、触发方式（经 `/resource_peek` 写 IMS/ICS，base64 写进 `/tmp/mr` 的脚本）见“RED 修正”。
    - develop 上 svm 与 vmx 都是 `x86 DM PASS`（`red-svm.log`、`red-vmx.log`）。svm 那份交换之后向量 3 的 guest 计数是 4，在 3–6 之内。
    - **变异**，svm 与 vmx 上都被杀掉：
        - `stale-target`（`mutant-stale-target.diff`：`ptdev_msi_set` 对 idx > 0 的向量不再重新绑定）：guest 计数那条断言通过了，在下一行的 trace 断言上失败：`AssertionError: ({1: 0, 3: 1}, {2: {}, 3: {73: 6, 75: 6}})`。两个向量（0x49、0x4b）都还留在第一次绑定的 pCPU3 上。
        - `first-unmask-only`（`mutant-first-unmask-only.diff`：`msix_sync` 在表项已经绑定过时只取消屏蔽，不再调 `ptdev_msi_set`）：在 guest 计数那条断言上失败。svm 是 `{1: (5, 0), 3: (6, 0), …}`，vmx 是 `{1: (6, 0), 3: (6, 0), …}`：向量 3 本该到 CPU1，却留在 CPU0 上。
- **审查**：PASS，有几个 nit，没有 hypervisor 的 bug。以下据协调者转述，我只核对了自检的改动：
    - 屏蔽状态下改写表项，会在取消屏蔽之前重新绑定，所以挂在 PBA 里的中断送到新的目标。
    - 不屏蔽直接改写的情况能自己恢复。
    - Function Mask 和 PBA 的处理是对的。
    - 3–6 这个范围有依据：在 QEMU 9.2.4 的 `e1000e_core.c` 里，EITR 节流定时器在 128 µs 后无条件调用 `msix_notify`。
    - **修了的 nit**：自检里 level 行那条检查永远不会失败。`6b83237e` 把它拆成单独一条，替换后的输入里有第二个 `e1000e_msix` 行，所以只过滤 edge 的变异现在能被杀掉。
    - **没有修的 nit**：两个向量的 IRTE 正好互换（纯交叉）时，这个变异不会被杀掉。实际上不可达：两个向量共用的映射代码已经由 edu 的按次迁移计数覆盖；MSI-X 路径上要是发生交叉，注入的消息也会一起交叉。
    - 迁移时屏蔽、PBA 的时序只读了代码，没有测。
- **门禁**（`22137d5c`，`gate/sum`）：5/5 rc=0。按 `pins.log`，vmx #1 和 svm #1 在 04:46:53 并行；svm #2（04:54:15）和 vmx #2（05:01:20）各自单独跑。

```
head 22137d5c make X86=vmx test-x86-dm rc=0 time=274s [on-D-s0]
head 22137d5c make test-x86-dm rc=0 time=422s [on-D-s1]
head 22137d5c make test-x86-dm rc=0 time=425s [on-D-s0]
head 22137d5c make X86=vmx test-x86-dm rc=0 time=353s [on-D-s0]
head 22137d5c make host-test rc=0 time=41s [local]
```

  - 新增的一行，以 svm #1 为例：

    ```
    MSI-X vectors 1 and 3 moved apart: to vCPU0/vCPU1 guest (6, 0)/(0, 6), host vectors 0x49/0x4b x6/x6 on pCPU3/pCPU2; swapped: guest (0, 6)/(6, 0), x6/x6 on pCPU2/pCPU3; CPU1 offline and online under them: (2, 0)/(2, 0), vector 1 back on CPU1 (0, 2)
    ```

  - host 一侧每次迁移、每个向量都恰好是 6 次，4 次运行都一样，也就是每次触发 2 条消息。VM2 是 `--cpu_affinity 3,2`，vCPU0 在 pCPU3 上：

| 迁移 | pCPU2（vCPU1） | pCPU3（vCPU0） |
|---|---|---|
| 1：向量 1 → vCPU0，向量 3 → vCPU1 | 0x4b ×6 | 0x49 ×6 |
| 2：交换 | 0x49 ×6 | 0x4b ×6 |

  - guest 计数（向量 1 / 向量 3）：

| 运行 | 迁移 1 | 迁移 2 | CPU1 下线时 | 向量 1 迁回 CPU1 |
|---|---|---|---|---|
| svm #1 | (6, 0) / (0, 6) | (0, 6) / (6, 0) | (2, 0) / (2, 0) | (0, 2) |
| svm #2 | (5, 0) / (0, 5) | (0, 5) / (6, 0) | (2, 0) / (1, 0) | (0, 2) |
| vmx #1 | (6, 0) / (0, 6) | (0, 6) / (6, 0) | (2, 0) / (2, 0) | (0, 2) |
| vmx #2 | (6, 0) / (0, 6) | (0, 6) / (6, 0) | (2, 0) / (2, 0) | (0, 2) |

    svm #2 有 3 个计数是 5，下线那一步有一个是 1。原因是两条消息在 guest 里合并成了一次，host 一侧仍然是 6 次。
  - **INIT/SIPI**：每份 transcript 里 INIT 6 条、SIPI 21 条，比上一片的 r2（5 和 20）各多 1 条，来自 MSI-X 下的那次 CPU1 下线。
  - **fault**：没有中断重映射的 fault，也没有 IRTE 相关的行。svm 是 0 行。vmx 有 4 行，都是预期的 DMA 拦截（3 行 `[hv] IOMMU: DMA blocked`，1 行 QEMU 的 `New fault is not recorded`），和之前一样。
  - **stdout**：和上一片 r2 的同一份运行对比，只多了 MSI-X 这一行。其他差异只有工作树路径、每个后端第一次运行时重编桩的 make 输出，以及 nc 那几行每次都不同的 md5。
  - 两个 parser 的自检 PASS，`host.log` 是 97 条 PASS、没有 FAIL，`commit-msg.log` rc=0；`stub-sha.txt` 与 xvsock 的完全相同。
- **`6b83237e` 沿用门禁结果**：它只改了自检。我在 `6b83237e` 上本机跑了 `run_x86_dm_test.py --self-test` 和 `run_x86_linux_test.py --self-test`，都 PASS（纯 parser，不起 QEMU）。
- **沿用的门禁**：`make test`、`test-linux`、rk3588 构建、`test-x86`、`test-x86-linux` 沿用 xvsock 门禁（`1ec8b672`，全部 rc=0），和上一片一样。理由是二进制和镜像都没变（stub sha 相同、4 个 pin 都是 OK），这些目标也不运行这个文件。
- **已知缺口**：
    - 两个向量的 IRTE 正好互换时测不出来（见“审查”）。
    - 不屏蔽直接改写 MSI-X 表项的情况没有跑到，因为 Linux 总是先屏蔽。
    - 64 位的表写入没有覆盖。
    - 没有覆盖 VT-d 的 posted 模式，也没有覆盖 lowest-priority。
