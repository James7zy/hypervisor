# x86 virtio-pci 设备支持 MSI-X（第 1 片：先做范围调查，再定最小切片）

状态：完成（结果见文末）。Jira：HV-5（virtio 虚拟化）。只涉及 x86：ARM 的 virtio 走 virtio-mmio，用不到这一段。

## 背景

- x86 DM 的 virtio-pci（`devicemodel/hw/virtio_pci.c`）只用 INTx：
  - `pci_lintr_request` / `assert`，vhost 的 irqfd 绑在 IOAPIC 的 virq 上；
  - common cfg 里的 `msix_config` 和 `queue_msix_vector` 固定回 `VIRTIO_MSI_NO_VECTOR`。
- DM 这一侧已经有 MSI-X 的基础设施：`pci_msix_supported()` 返回 true，ivshmem 就在用 MSI-X 门铃（2026-12-22-x86-dm-msix）。
- ACRN 的 virtio 设备默认走 MSI-X。INTx 的问题：
  - 一条线由多个设备共享（2026-12-22-dm-intx-sharing），每个中断都要读一次 ISR；
  - 中断不能跟随各个队列分别设置亲和性。
- x86-dm-msix 那一片的 spec 里已经把「virtio-pci 仍然用 INTx」记为已知缺口。

## 本片要先回答的问题（交给 RED 调查）

1. **实现路径**：virtio-pci 加 MSI-X 至少要做哪些事？包括：
   - MSI-X capability、table 和 PBA 放在哪个 BAR；
   - common cfg 里 `msix_config` 和 `queue_msix_vector` 的读写语义；
   - 通知怎么发：DM 自己发的 MSI 走哪个 hypercall，ivshmem 怎么做；
   - vhost 的 irqfd 能不能用 MSI。这要看 HSM 的 irqfd 能不能投递 MSI，x86 hsm.ko 和 hypervisor 两边都要查。
   - 参考 ACRN 的 `devicemodel/hw/pci/virtio/virtio.c`（`vq_interrupt`、`virtio_set_modern_bar`、MSI-X 部分）。
2. **最小的第一片**：在不改 hsm.ko、不换镜像的前提下，能先做到哪一步？例如：
   - 非 vhost 的设备（console、blk、rng、input 等）走 MSI-X，由 DM 自己发；
   - vhost 设备在 guest 打开 MSI-X 时怎么办：拒绝打开，或者退回 INTx（Linux 允许 per-vq vector 为 NO_VECTOR，这时会退回读 ISR 吗？要查清楚）。
3. **验证手段**：x86 Linux gate 能看到什么？`/proc/interrupts` 里会出现 virtio 的 PCI-MSI 行。现有的 INTx 计数断言需要怎么调整？
4. **风险**：
   - 共享 INTx 那一片的测试；
   - vsock / vhost 的 gate；
   - 有没有哪一项需要换镜像，比如 DM 二进制要换（DM 本来就在 initramfs 里）。

## 设计模式

- 候选：复用 ivshmem 已有的 MSI-X 路径（pci_core 的 msix 辅助函数），做法和 pci_core 里给设备挂中断能力的方式一致，不新造结构。具体由调查结果决定。

## 调查结论与第 1 片的决定（2026-12-22）

调查报告：rk3588-gates/xvmsix/red/scope.md，文件和行号证据都在里面。

**结论**
- DM 这一侧的 MSI-X 已经齐全，可以直接复用：
  - `pci_emul_add_msixcap`（MEM32 4K 表 BAR，最多 8 个向量）；
  - `pci_emul_msix_tread` / `twrite`；
  - `pci_generate_msix`（含 mask、PBA 和重放）；
  - INTxDIS 门控。
- DM 发 MSI 走 `vm_inject_msi` → `HV_HSM_IOCTL_INJECT_MSI` → `HC_VM_INJECT_MSI`。所以 hsm.ko 和 hypervisor 都不用改。
- HSM 的 irqfd 只能操作线（pulse 或 raise），不能投递 MSI。不过 vhost 的 call fd 是 DM 自己读的，问题出在别处：每个设备只有一个 call fd，而且固定 signal `queues[0]`。
- Linux 不会在同一个设备上混用 MSI-X 和 INTx（`vp_find_vqs`：EACH → SHARED_SLOW → SHARED → INTx），所以可以按设备分别决定用哪种。
- ACRN 给 nvq+1 个向量，表放在 BAR 1，默认用 MSI-X，`--virtio_msi` 可以全局关掉。

**第 1 片的决定**
1. virtio-pci 加 MSI-X capability，nvq+1 个向量，表放在 BAR 1。BAR 1 的访问交给 pci_core 的 msix 辅助函数处理。
   - 如果 nvq+1 超过 8，就不提供 MSI-X capability，设备继续用 INTx。这是一个 guard，现有设备最多 3 个队列，碰不到。
2. common cfg 里 `msix_config` 和 `queue_msix_vector` 的写入：值小于 table_count 或者等于 NO_VECTOR 时保存，其他值读回 NO_VECTOR。`transport_reset` 时全部清回 NO_VECTOR。
3. `pci_notify` 的行为：
   - MSI-X 打开时，向量已映射，就发 `pci_generate_msix`；
   - MSI-X 打开但向量是 NO_VECTOR，不发中断；
   - MSI-X 没打开，照旧走 INTx。
   
   INTx 照旧申请。
4. 只给没有 eventfd 的设备提供：net（不论带不带 vhost）和 vsock 继续只用 INTx。
5. **默认关闭**：DM 加一个开关，由 RED/GREEN 定名字，参照 ACRN `--virtio_msi` 的写法。理由是：
   - 现有 gate 里共享 INTx 的那一组设备，和 rng 的电平中断（VMX 的 EOI-induced 来源），都依赖 INTx；
   - 默认打开要改大约 8 处断言，还会丢掉这部分覆盖。
6. 新 DM 通过 x86 initramfs 换镜像进来。arm64 的 DM 不受影响，这些代码只在 `DM_X86_SRCS` 里。

**第 2 片（另做）**
- vhost 每个 vring 一个 call fd；
- 再评估要不要把默认改成 MSI-X。

**设计模式**
- 复用 ivshmem 已有的 MSI-X 能力（pci_core 的辅助函数），这相当于 Template/Strategy 式的中断出口：`pci_notify` 按设备状态选一条出口，不新造抽象。

**验证**
- RED 在 host 上扩展 `virtio_pci_test.c`，要求 develop 上失败。
- gate：run_x86_dm_test 第一个 VM2 打开开关后：
  - virtio0、virtio1 只出现 PCI-MSIX 行，而且计数在增长；
  - virtio2（net）仍然走 IO-APIC。
  
  其余 VM 保持 INTx，现有断言不变。

## RED 修正（test e2dcd9af）

- **开关**：DM 命令行加 `--virtio-msix`，默认关；C 接口是 `virtio_pci_use_msix(int on)`，在 host 测试里用 weak 声明。
  - 只给 x86 用：arm64 遇到这个开关直接报错，因为那边是 virtio-mmio；没有 `--kernel` 时也拒绝。
- **BAR 布局**：MSI-X 的 BAR1 占 4 KiB，后面所有设备的 BAR 地址都会往后移，gate 里的 IOMEM、NIC 和 vsock 的门铃地址都跟着改了。
  - GREEN 必须保持 vdev_init 里先分配 BAR4、再分配 BAR1 的顺序。
- **develop 上的失败**：
  - host 上的 `virtio_pci_test` 报 FAIL（410 项断言），失败行是 150、669、671、678–693、185 ×6、730–743；
  - D 上跑 svm 的 DM gate：develop 的 DM 不认这个开关，VM2 起不来，rc=2。
- **原型**（hv-artifacts/xvmsix/prototype.diff，约 235 行）：
  - host-test 全部通过；
  - 候选 initramfs `ccacbc28` 在 D 上跑 svm 的 test-x86-dm 通过：console/disk 的 MSI-X 计数 0/1 → 2/68，NIC 的 INTx 0 → 38。

## 结果

- **提交**（基于 develop `573a9f89`）：
  - **feat `5e303a0a`**：`devicemodel/hw/virtio_pci.c`、`devicemodel/include/virtio_pci.h`、`devicemodel/core/main.c`，3 个文件 +85/−12。DM 新增开关 `--virtio-msix`，只在 x86 上有。
    - 和原型（`red/prototype.diff`）有两处不同：
      - 去掉了 arm64 的分支。原型在 arm64 上遇到这个开关会打印 `--virtio-msix: virtio-mmio here, no MSI-X`；现在 arm64 根本不认识这个开关，按未知选项处理，打印 usage 退出（rc 2，据协调者转述）。
      - main.c 里的用法字符串、选项解析和「没有 `--kernel` 时拒绝」都放在 `#ifndef GUEST_VIRTIO_BASE` 下。
    - **DM 二进制**（`gate/stub-sha.txt`）：arm64 的 hyper-dm 逐字节不变（`b4bfff70`）；hyper-dm-x86 从 `6dc20fe8` 变为 `f80916c7`。
  - **test `24658852`**：`tests/host/virtio_pci_test.c`（415 项断言）、`tests/run_x86_dm_test.py`、`tests/x86-linux-gate.sha256`。
    - 重新 pin initramfs：`307e0683` → `0182f7a3`。按协调者转述，只有 `bin/hyper-dm` 不同。
    - 本机的 `hv-artifacts/x86-linux-gate/initramfs.cpio.gz` 就是 `0182f7a3`。备份在 `archive/linux-gate-backup/x86-initramfs.cpio.gz.pre-xvmsix`，是 `307e0683`。D 上的备份没有核对。
    - 测试提交的演变：
      - RED 时是 `e2dcd9af`，在 develop 上；
      - 改基到 feat 之上，成为 `c23be88f`，QEMU 门禁就在它上面跑；
      - 再并入审查 M1，成为 `24658852`。`c23be88f` 到 `24658852` 只在 `virtio_pci_test.c` 里加了 13 行：一个 `tbl_rd` 辅助函数和一条 BAR1 读的断言。
- **GREEN 冒烟**（`hv-artifacts/xvmsix/cand2/`）：
  - 候选 hyper-dm-x86 是 `f80916c7`，initramfs `0182f7a3`，和最终 pin 一致；
  - `smoke-svm.log` 里 `VM2: MSI-X console/disk 0/1 -> 2/67 …, NIC INTx pin 19 0 -> 38`，`x86 DM PASS`。
- **审查**：PASS，有 nit。以下据协调者转述：
  - **符合 Virtio 1.x**：
    - 向量值做了校验；reset 时清回；NO_VECTOR 不发中断；
    - mask 和 PBA 交给 `pci_generate_msix` 处理；
    - ISR 仍然会置位，但无害。
  - **Linux 侧**：`vp_find_vqs` 用 EACH 方式时需要的向量数够用；没有回调的 vq 也没问题。
  - **无竞争**：全部在 DM 的 loop 线程上执行。
  - **带 eventfd 的设备不提供 MSI-X**：vhost 依赖 eventfd。
  - **变异**：14 个里杀掉 13 个。
  - **M1**：BAR1 读路径没有测试。
    - 已在 test 提交里补上，`gate/m1/mutant.log` 可以核对：BAR1 读的变异（`if (baridx == 99)`）用旧测试 `c23be88f` 时 rc=0、`virtio_pci PASS (410 assertions)`，存活；用新测试 `24658852` 时 rc=1，`FAIL tests/host/virtio_pci_test.c:722`，被杀。
  - **nit**：显式的 NO_VECTOR 检查是多余的，但保留。
- **门禁**（`rk3588-gates/xvmsix/gate/sum`，QEMU 都在 `c23be88f` 上）：

```
head c23be88f make X86=vmx test-x86-dm rc=0 time=281s [on-D-s1]
head c23be88f make test-x86-dm rc=0 time=411s [on-D-s0]
head c23be88f make X86=vmx test-x86-dm rc=0 time=213s [on-D-s1]
head c23be88f make test-x86-dm rc=2 time=347s [on-D-s0]
head c23be88f make X86=vmx test-x86-linux rc=0 time=198s [on-D-s1]
head c23be88f make test-x86-linux rc=0 time=345s [on-D-s0]
head c23be88f done
MUTANT (pci_notify also raises INTx under MSI-X) make test-x86-dm (svm) rc=0 time=428s [on-D-s0]
head c23be88f make test-x86-dm rc=0 time=414s [on-D-s1]
```

  - `pins.log` 显示是成对并行跑的：x86dm-1 和 vmxdm-1 在 15:34:00；x86dm-2 和 vmxdm-2 在 15:40:51；xlin-svm1 和 xlin-vmx1 在 15:46:38；x86dm-3 在 15:53:14。所以 rc=2 的那一行是 svm 的第 2 次。
  - **开了开关的 VM2 的中断计数**，取自各日志的 `VM2: MSI-X …` 行：

    | 运行 | console/disk 的 MSI-X | NIC 的 INTx（pin 19） | 结果 |
    |---|---|---|---|
    | svm x86dm-1 | 0/1 → 2/67 | 0 → 38 | `x86 DM PASS` |
    | svm x86dm-2 | 0/1 → 2/66 | 0 → 35 | rc=2：后面一个阶段超时（见已知缺口） |
    | svm x86dm-3 | 0/1 → 2/65 | 0 → 37 | `x86 DM PASS` |
    | vmx vmxdm-1 | 0/1 → 2/77 | 0 → 30 | `x86 DM PASS` |
    | vmx vmxdm-2 | 0/1 → 2/62 | 0 → 31 | `x86 DM PASS` |
    | svm 变异（INTx 与 MSI-X 同时发） | 0/1 → 2/71 | 0 → 38 | `x86 DM PASS`（存活） |

  - **xlin**：svm 和 vmx 各 1 次，都是 `x86 Linux PASS`。
    - 共享 INTx 的检查仍然成立：`VM2 GSI 17 shared by its console (00:01.0, virtio0) and GPIO (00:05.0, virtio4) … nothing unhandled`。
    - rng 走 LEVEL irqfd 那一行也仍在（`GSI 19 through the LEVEL irqfd`）。据协调者转述，它就是 VMX EOI-induced 检查的来源。
  - **二进制的 sha**（`gate/stub-sha.txt`）：svm `70b2e44c…`、vmx `c7275bde…`、pf `2711affc…`、pfsvm `95ef7597…`、arm64 qemu_virt `e7e4f105…`、rk3588 `28e6d9ee…`、arm64 DM `b4bfff70`，都和 hsan 门禁相同。所以 stub 和 arm64 的目标沿用之前的结果。
  - **host-test**：
    - `24658852`（`gate/m1/`）：clean 构建 rc=0，78 s；`virtio_pci PASS (415 assertions)`；0 条 FAIL；0 处 `Sanitizer` / `runtime error`；两个 parser 自检 PASS。
    - `c23be88f`（`gate/local-sum`）：rc=0，78 s，那时是 410 项断言。
    - **只有 feat、没有 test**（`gate/featonly*.log`）：dm-x86 能构建（`f80916c7`），host-test rc=0，`virtio_pci PASS (328 assertions)`。
  - **变异 `pci_notify` 在 MSI-X 下也拉 INTx**（`gate/mutant.log`）：
    - host 测试杀掉了它：rc=1，`FAIL … virtio_pci_test.c:732`、`:735`、`:738`；
    - 用这个变异的 DM（`a9358d55`）换进 initramfs（`5177e9a5`，只换了 `bin/hyper-dm`）跑 svm 的 DM gate，rc=0，存活。
- **已知缺口**：
  - **INTx 和 MSI-X 同时发**：这个变异能通过 DM gate，因为 guest 从来不会申请那条 INTx 的 IRQ。只有 host 测试能杀掉它。
  - **svm DM 第 2 次超时**（`gate/d/x86dm-2.log/x86-dm-gate.log`）：
    - 超时发生在之后的一个 VM2 启动阶段：hypervisor 打印了 `SVM: VM2 SIPI vCPU1`、`vCPU2`、`vCPU3`，也就是 4 个 vCPU。
    - guest 的最后一行是 `sched_clock: Marking stable`，之后再没有 `[hv]` 行，等的是 `x86 guest up`。
    - 本片的计数行在这之前已经打印出来了（2/66、35）。
    - 据协调者转述：这个阶段是共享 pCPU 的 VM2，不带 virtio，也不开开关；判断为 svm SMP 启动的偶发故障，和本片无关。
    - 同一个 head 上第 3 次通过。这可以作为一个诊断切片的候选。
    - 2026-12-23 补：诊断切片在约 490 次 svm 启动里没有复现这次卡住，已记为罕见的 svm 偶发问题（[spec](2026-12-23-svm-smp-boot-hang.md)）。
  - ~~vhost-net 和 vsock 仍然走 INTx。要等每个 vring 都有自己的 call fd（第 2 片）。~~
    - 2026-12-23 补：已关闭。vhost 现在每个 vring 一个 call eventfd，eventfd 设备在 `--virtio-msix` 下也走 MSI-X（[spec](2026-12-23-x86-vhost-vring-call.md)）。
  - ~~默认仍然是 INTx。~~ 2026-12-23 补：现在默认走 MSI-X，`--virtio-intx` 可以关掉（[spec](2026-12-23-x86-virtio-msix-default.md)）。
  - 没有在裸机上跑过。

