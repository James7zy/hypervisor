# HV-057：AMD-Passthrough 出口场景

**状态**：完成，评审和门禁结果见下文。
**Linear**：H-275。**批次**：AMD-Passthrough 的出口票。前置票：XL-022（H-271）、HV-028/AMD（H-272）、HV-027/AMD（H-273）、HV-019/AMD（H-274）。
**架构覆盖**：只改测试（`make test-x86` 的 q35 场景 `pt.txt`），没有改 hypervisor 代码。

## 验收项与证据

前四张票已经把 `pt.txt` 搭起来了，这张票只补上 guest 一侧还缺的两项：guest 自己驱动的 DMA，以及 VM0 的负例。

| 验收项 | 证据（`pt.txt`） | 来自 |
|---|---|---|
| 1 VM1 在配置空间看到 edu，BAR 改不了；读 ID 得到 0x010000ed，期间没有 NPF 退出 | `pt1` 经配置端口检查 ID、BAR 探测和恢复、命令掩码；直接读 BAR0，`done VM1 (x1=0x10000ed)` | H-273 |
| 2 edu DMA 从设备拷到 VM1 自己的 RAM，数据正确 | `pt1` 用 GPA 让 edu 把 VM1 的 8 字节拷进设备缓冲区，再拷回 VM1 的另一个字，比较；失败位 0x400 | 本票 |
| 3 edu DMA 的目标在 VM1 之外：被拦截，目标内存没变，两个 VM 继续运行 | `pt1` 把 DMA 的目标设成 GPA 0x40216010，即 VM1 自己那个字的后备 HPA（在它 2 MB 窗口之外）；那个字里的哨兵值必须不变，失败位 0x800。hypervisor 自检另外检查 VM0 的 RAM 没被写（`VM0 RAM untouched; outside blocked`）。“继续运行”：VM1 在被拦截的 DMA 之后打印 done，之后还有那行 NPF；`run_x86_test.sh` 不检查行的先后，`pt0` 可能在这次 DMA 之前就已经 done，所以 VM0 一侧只能证明 hypervisor 在拦截之后仍然正常 | 本票；H-272 |
| 4 edu 的 INTx 经 ptdev 到 VM1，两次，中间有 EOI | `pt1` 在 vIOAPIC 引脚 16 上恰好收到两次；自检 `arrival: masked` | H-274 |
| 负例：VM0 读 edu 的配置空间得到全 1 | 新 guest `pt0`（VM0）经机制一读 0:4.0 的 ID，`done VM0 (x1=0xffffffff)`。VM0 没有直通设备，不注册配置端口，所以它的每次读都落到“没人认领：全 1”。这一项能发现 edu 被分给 VM0、VM0 的端口直通到硬件、或者配置端口把 edu 漏给 VM0；按设备过滤的正确性由 `pt1` 的 0x02 检查（VM1 读 0:0.0 得到全 1）覆盖 | 本票 |
| 连跑 3 次都绿；`make test`、`make test-x86-linux`、`make test-x86-dm` 不回退 | 见 Linear 收口评论 | |

**决定：第 3 项的目标选 VM1 自己的后备 HPA，不选 VM0 的 RAM。** 如果 IOMMU 不翻译，DMA 地址就按 HPA 落地，正好写进 guest 自己要检查的那个字，guest 能直接看到结果，不需要别的 VM 配合。VM0 的 RAM 由 hypervisor 自检覆盖。为了让这个 1 GB 以上的地址不被截断，场景里的 edu 加了 `dma_mask=0xffffffff`（edu 默认只保留 28 位）。

**决定：不要求日志里出现 `IO_PAGE_FAULT`。** QEMU 9.2 的 AMD-Vi 对 PTE 为 0 的访问只是丢弃，不写事件（H-272 记下的模拟器缺口）。验收改用“目标不变、两个 VM 都打印 done”。事件的解码有 host-test 覆盖（`amdvi_test`）；真机上的事件日志留到真机验证时再看。

**模式**：没有新结构。`pt0` 沿用 `basic` guest 的形状（一次 HC_GUEST_DONE）；DMA 用 `pt1` 里一个宏，和已有的 `CFGRD`/`WAITN` 写法一致。

## 测试

- `tests/x86/guest/pt0.S`（新）：VM0 的配置端口读。
- `tests/x86/guest/pt1.S`：新增失败位 0x400（DMA 拷贝）、0x800（越界写被拦截）。
- `Makefile`：q35 场景的 VM0 换成 `pt0`，edu 加 `dma_mask`。
- `tests/x86/expect/pt.txt`：`done VM0 (x1=0xffffffff)`。
- 变异检查：QEMU 改成 `amd-iommu,pt=on`（设备 DMA 不经翻译），`pt1` 得到 `x1=0xe00010000ed`，即 0x400 和 0x800 都置位（另有 0x200：pt=on 下中断路径也不同），hypervisor 自检打印 `VM1 RAM NOT written ... outside WRITTEN`，gate 失败。
  第一版的越界检查用 0 作哨兵，pt=on 时 edu 缓冲区里也是 0，变异没被发现；改成非零哨兵之后才能发现。

## 已知缺口（AMD-Passthrough 批次整体）

批次到这里结束。下面这些都在各自的 spec 里，集中列在这里，供真机直通开始前对照：

- FLR、Memory Space 关闭时 BAR 仍映射、桥类功能不拒绝、隔离组（ACS）不检查（H-273、ADR-0043）；
- `vm_reset` 不清配置端口状态（H-273）；
- 带直通设备的 Linux VM（H-273）；
- IVMD 被忽略；QEMU 上测不到 `IO_PAGE_FAULT`（H-272）；
- 只处理第一个 I/O APIC 的前 24 个引脚；COM1 仍靠轮询；`HC_PTDEV_ASSIGN` 的绑定在销毁时不释放（H-274）。

## 独立评审（关卡②，R3）

结论：approve with changes，没有 major，三项 minor 都只涉及文字。评审反汇编了构建出来的 `pt1`，核对了以下几点，都没有问题：
- edu 寄存器的用法，以及 IRQ 位没有置上（DMA 不会多出一次 INTx）；
- 立即数地址（0x40216010 = `HPA_OF(WORDS + 16)`）；
- 寄存器没有被破坏；宏里的局部标号在各次展开里各自解析；
- WORDS 不和代码、页表、栈重叠；
- 每个检查在对应性质被破坏时都会失败。

| 发现 | 处理 |
|---|---|
| m1 VM0 的负例比看上去宽：VM0 没有配置端口，读到的全 1 来自“没人认领” | 验收表里写清楚它能发现什么、不能发现什么 |
| m2 “两个 VM 继续运行”对 VM0 只是间接证据（行的先后不检查） | 验收表写明证据的范围 |
| m3 `pt_dma_test.h` 说 edu 只保留 28 位，VM1 的 edu 现在不是 | 改注释 |
| n 第三次 DMA 超时时报的是 0x400，不是 0x800 | 不改：gate 照样失败，只影响定位 |
| n `HPA_OF` 写死了 0x40200000 | 注释指向 `BOARD_SVM2_RAM_PA` |
| n 0x800 只能发现写到那一个主机地址的情况 | 已知限制；自检的 32 MB 和 VM0 RAM 两项覆盖别的目标 |

## 门禁

见 Linear H-275 的收口评论。
