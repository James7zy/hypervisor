# ARM：静态 VM 只把留给 DM 的地址转发给 DM

> 日期：2026-12-24。关联：HV-1（CPU 虚拟化与 VM 管理）。设计见 [spec](../superpowers/specs/2026-12-24-static-vm-forward-window.md)；
> 调查与 RED 见 `hv-artifacts/rk3588-gates/fwin/red/scope.md`。fix `62d34678`，test `6a357128`，基于 develop `ba559ea6`。
> 来源：[外部 abort 报告](2026-12-24-arm-external-abort.md)的已知缺口「没有消费者的静态 VM1 停在 BLOCKED_IO」。

## 问题

arm64 上，用户 VM 访问一个既没有 Stage-2 映射、也没有 EL2 设备的地址，以前一律转发给 Service VM（`data_abort_mmio.c` 的 `mmio_forward`），不看这个 VM 有没有 DM、地址是不是 DM 的。

- **静态 VM1**：它的 io_req 页一直存在，所以 `mmio_forward` 的“没有页就失败”永远不触发。VM1 读一个错地址，请求发布出去，vCPU 进入 BLOCKED_IO；没有 DM 时没人应答，vCPU 就永远等着，hypervisor 一行日志都不打。QEMU 实测：`vCPU 1.1 pCPU 1 BLOCKED_IO queued 0 io 0`（`red/logs/red-test-linux.txt`）。外部 abort 那一片的探针在 4 次采样、约 20 s 里看到的也是这样。
- **DM 启动的实时 VM2**：DM 对 `--rtvm` 根本不开 io_req 客户端（`devicemodel/core/main.c`），但 hypervisor 照样把它的无主访问转发出去，同样没人应答。
- hypervisor 不知道静态 VM 的 DM 设备在哪里：`0x09010000`、`0x0b000000` 在 `hypervisor/` 里都 grep 不到；HSM 的消费者有没有附着，只有 Service VM 的内核知道。

等待本身是有意的（ADR-0038：VM 比 DM 活得久，DM 可以后附着），但只对 DM 真正提供的设备有意义。任意错地址也这样等，等于丢掉一个 vCPU。

## 谁受影响

| VM | 以前 | 现在 |
|---|---|---|
| Service VM（VM0） | 不转发，注入外部 abort（上一片） | 不变 |
| qemu_virt 静态 VM1 | 全部转发；没有 DM 时永远等 | 只转发声明的 3 个 DM 地址；其他注入外部 abort |
| rk3588 静态 VM1 | 全部转发（板上 VM1 没有 DM 设备，板上脚本也不给它起 DM） | 什么都不转发，全部注入外部 abort |
| DM 启动的非实时 VM2 | 全部转发；DM 没设备时读全 1、写丢弃 | 不变 |
| DM 启动的实时 VM2 | 全部转发，没人应答 | 不转发，注入外部 abort |
| x86 的所有 VM | 静态 VM 从不转发（`x86_io_forwards`） | 不变，x86 没改 |

qemu_virt 上 VM1 的 DM 设备就是这些（scope.md Q1）：

| 地址 | 大小 | 是什么 |
|---|---|---|
| `0x09010000` | 4 B | HSM 的 io_req 测试探针 `HV_HSM_IO_TEST_IPA`（`guest/hsm/hsm_uapi.h`），DM 的测试设备 `devicemodel/hw/testdev.c` |
| `0x0b000000`、`0x0b000200` | 各 0x200 | virtio-mmio 槽 0（`--test-dev`）和槽 1（`--vcon`），`guest/arm64/qemu_virt.dts` 的 `HV_VM == 1` 部分，DM 布局在 `devicemodel/arch/arm64/guest_layout.h` |

## 现在的规则

转发前多一个判定 `dm_serves(m, ipa, size)`（`data_abort_mmio.c`）：

- **DM 启动的 VM**：不是实时 VM 就转发，是实时 VM 就不转发。与 x86 的 `x86_io_forwards` 同一条规则。
- **静态 VM**：只有整个访问都落在它配置里声明的某个窗口内才转发。写法是 `ipa >= base && size <= len && ipa - base <= len - size`，在地址空间顶端也不会回绕；`size` 为 0 的空窗口什么都不匹配。
- **其余**：返回 -1，交给 `vmexit.c` 已有的路径：打印 fault 行（按 VM 限流），向 guest 的 EL1 注入同步外部 abort，和 Service VM 读一个没有设备的地址完全一样。
- **窗口内仍然等**：没有 DM 时 vCPU 照样 BLOCKED_IO，DM 后来附着就应答（ADR-0038）。窗口是静态配置，和 DM 的死活无关：窗口内永远可能有 DM 来，窗口外永远不会有。

```mermaid
flowchart TD
    A["用户 VM 的 ISV=1 访问<br/>不在 Stage-2，不在 EL2 MMIO 总线"] --> B{"dm_serves？"}
    B -->|"DM 启动的 VM"| C{"实时 VM？"}
    C -->|否| F["mmio_forward：发布 io_req，vCPU BLOCKED_IO<br/>DM 应答后完成（DM 晚到也行）"]
    C -->|是| X["返回 -1"]
    B -->|"静态 VM"| W{"整个访问在某个<br/>arch.fwd_win 窗口内？"}
    W -->|是| F
    W -->|否| X
    X --> S["vmexit.c：打印 fault 行<br/>注入同步外部 abort（DFSC 0x10）"]
```

### 窗口放在哪里

- `struct vm_config_arch` 的 `fwd_win[2]`（`hypervisor/arch/arm64/include/arch/vm_config.h`），每个窗口是 `{ base, size }`。只有 arm64 用，所以放在 arch 部分，x86 的构建不变。
- qemu_virt 的 `board.h` 定义 `BOARD_VM1_FWD_WIN = { 0x09010000, 4 }, { 0x0b000000, 0x400 }`，`vm_configs.c` 的 SVM 和 Linux 两个分支的 VM1 都用它。rk3588 和 x86 不定义，VM1 没有窗口。
- 用了 2 个槽，正好够；再多就要扩槽。

### 为什么声明窗口，而不是问 DM 在不在

问“HSM 有没有消费者附着”要新加 hypercall，而且结果取决于 DM 的时机：

1. DM 晚到：VM1 先访问、DM 后启动（Linux 门禁的 e2e 就是后台起消费者后立刻探测），按附着判定会把合法的设备访问变成外部 abort；
2. DM 被 `kill -9` 后重启：HSM 保留着“运行但未附着”的消费者，hypervisor 看到什么都不对；
3. 判定和附着之间没有锁，任何快照都可能过期。

ACRN 只把 `POST_LAUNCHED_VM` 的 -ENODEV 访问送进 HSM，pre-launched VM 的访问读全 1；它没有“静态 VM 也有 DM 设备”这种混合形态。KVM 的用户态 VMM 一定在（VMM 死了 VM 也死了），所以不用知道谁在听。本工程两种都有，声明窗口是最小的办法。

判定是一个小函数（策略按 VM 类型选择），没有做成函数指针表：x86 已有自己的 `x86_io_forwards`，两边各一个判定，不另造通用的转发策略钩子。

### 加一个给静态 VM 的 DM 设备，现在要做什么

以前在 `qemu_virt.dts` 的 `HV_VM == 1` 部分加节点、在 DM 里实现设备就够了。现在还要把它的地址加进 `board.h` 的 `BOARD_VM1_FWD_WIN`，否则 VM1 访问它会拿到外部 abort，而不是等 DM。检查是两道 host 测试串起来的：

- `stage2_build_test` 核对 VM1 的窗口正好是 `HV_HSM_IO_TEST_IPA`（4 B）和 DM 布局里两个 virtio-mmio 槽（`GUEST_VIRTIO_BASE`，`2 * GUEST_VIRTIO_STRIDE`），这些地址在 Stage-2 里都没有映射（否则根本到不了转发路径），Service VM 没有窗口，rk3588 的 VM1 也没有；
- `guest_fdt_compare.py --virtio` 原来就把 DM 布局和 VM1 的设备树绑在一起。

## 不受影响的

- DM 启动的非实时 VM 的所有请求（包括 vhost、ioeventfd，它们处理的都是已经转发的请求）。
- 直通窗口（`dev_win`、pt_mmio、pt_pci）在 Stage-2 里已经映射，不陷入，不经过这里。
- `vm_set_mmio_window`（`vm_config.mmio_base/size`）只对 DM 启动的 VM，是 MAP 的目标，不是转发判定。
- ISV=0 的解码路径本来就不转发，没有设备就注入外部 abort；本片没改。
- SVM 场景里 VM1 只转发 `0x09010000`，在窗口内。

## 测试（`6a357128`）

- **host 测试**（`tests/host/data_abort_test.c`，`test_forward_windows`）：
  - fixture 里的 VM1 改成 DM 启动的 VM，原来的转发用例意思不变；
  - DM 启动的 VM 转发每个无主访问；静态 VM 只转发整个落在窗口里的（窗口首地址、最后一个字），跨出窗口末尾、窗口外、`0x2000000000` 都不转发；实时 VM 一个都不转发；
  - 不转发时断言返回 -1、没有发布、没有 upcall、vCPU 仍 RUNNING、ELR 没动；
  - 一个伸到地址空间顶端、排在空槽后面的窗口照样转发。
- **host 测试**（`tests/host/stage2_build_test.c`）：上一节说的窗口核对。
- **Linux 门禁**（`tests/integration/run_linux_xvm_test.py`）：
  - **late DM**：没有 DM 时 VM1 探测 `0x09010000`，必须看到 vCPU 1.x BLOCKED_IO；然后起 DM，探测返回 0，DM 的输出与 `--test-dev` 那一步一致。develop 上也通过，它守的是“窗口内等待”的语义。
  - **VM1 读 `0x2000000000`**：和 VM0 一样用 `mmio_peek.ko` 读，要求 insmod 被杀（139）、出现 `Internal error: synchronous external abort: 0000000096000010 [#1]`、vCPU1 继续跑。develop 上失败：`VM1's insmod not killed by an abort: [], BLOCKED_IO vCPU1`。这一步放在 VM1 看门狗复位之前，因为复位会清掉 oops。门禁中段扫 transcript 的 “panic in log” 检查不再整段跳过这次有意的 abort：它要求这里恰好是预期的那一个 oops，此外检查要找的东西一个都不能有；门禁脚本的解析自检覆盖了这一点。
  - **实时 VM2 读 `0x9010000`**（非实时 VM2 的 RTC 所在地址）：必须注入外部 abort、insmod 被杀，而不是等。
- **反向验证**（D 上，临时改动，没有提交）：把 `dm_serves` 里的 `return !c->rt` 改成 `return true`（`green/mutant-rt-dropped.diff`），`make test-linux` 失败（`green/test-linux-mutant-rt-dropped.log`，rc=2）：门禁在实时 VM2 的 PMU 那一步之后超时，超时处是 VM2 的提示符和 RCU stall，即实时 VM2 的那次读没有返回（从日志推断，门禁没有打印是哪一步）。所以实时 VM2 那一步确实能抓住“实时 VM 照样转发”。
- 只有 fix 一个提交时 host-test 照样通过（`green/host-test-fix-alone.log`，data_abort_test 3822 条断言），因为 fix 自己改了 fixture 里 VM1 的装载方式。

## 门禁

`gate/sum` 和 `board/sum` 跑在 fix `21300c95`、test `2f7ba739` 上。之后 fix 只改了一句注释和 Makefile 的依赖，test 改了上面说的 panic 检查；四个 hypervisor 构建（arm、rksmmu、svm、vmx）的二进制与合入的 `62d34678` / `6a357128` 逐字节相同（`green-rv/bins.txt`），又在 `6a357128` 上跑过一次 `make test-linux`。

### D 上的 QEMU

| 项目 | 提交 | 次数 | 结果 |
|---|---|---|---|
| `make test` | `2f7ba739` | 2 | 都是 rc=0（711 s、876 s），57 个 `ALL PASS`，失败行与 develop 同形（pause_fault 的预期反例）；mmio_fwd 里 VM1 访问 `0x09010000`（在窗口内）照常转发，PASS |
| `make test-linux` | `2f7ba739` | 2 | `Linux XVM PASS`，rc=0（364 s、338 s）。新的三步都通过：late DM（vCPU 1.1 / 1.0 在没有 DM 时 BLOCKED_IO，DM 起来后应答）、实时 VM2 读 `0x9010000` 拿到外部 abort、VM1 读 `0x2000000000` 拿到外部 abort 且 vCPU1 继续跑。每份 transcript 里恰好 1 行 `s2 fault ... vm=1`（`0x2000000000`）和 1 行 `vm=2`（`0x9010000`），VM1 窗口内的 DM 设备照常转发 |
| `make test-soak` | `2f7ba739` | 1 | rc=0，1821 s，`SOAK PASS seconds=1801 samples=30` |
| OP-TEE `dm_tee` | `2f7ba739` | 1 | rc=0 |
| `make test-linux` | `6a357128` | 1 | `Linux XVM PASS`，rc=0 |
| `make host-test` 与静态检查 | `6a357128` | 1 | rc=0；`data_abort_test` 3863 条断言 0 失败，`stage2_build` 0 失败；check-arch-boundary、check-offsets（含 target） |
| x86 | `2f7ba739` | — | 没有在 D 上跑：与 develop `ba559ea6` 相比 30 个 `.bin` 逐字节相同；4 个 ELF（linux、svm_x86 / _pt / _wx）去掉调试信息和 `.comment` 后相同，差别来自 x86 `vm_config.h` 删掉的那句注释挪动了调试行号 |

### RK3588

1 次上电（`board/sum`，hypervisor `e2aaa5fb`，linux_smmu，`2f7ba739`）。rk3588 的 VM1 没有窗口，板上也没有哪一步需要它：VM1 的设备树里只有 EL2 模拟的 vUART、vGIC、vITS，陷入的 ECAM，以及直通的网卡 BAR，板上脚本从不给 VM1 起 DM。

| 项目 | 次数 | 结果 |
|---|---|---|
| Linux 回归（`hv-boot-linux.py`，`HV_SEA=1`） | 1 | rc=0，所有标记都出现（idle WFX、VM2 应答、回收、PMU、外部 abort、两个 VM 应答） |
| VM1 读 `0x2000000000`（新加的一步） | 1 | 用户态 `devmem` 退出码 135；`mmio_peek.ko` 退出码 139，`Internal error: synchronous external abort: 0000000096000010 [#1] SMP`；vCPU1 继续跑；之后 VM1 的网卡照常（tx 3→6，中断 5→8） |

- hypervisor 只打了 5 行 `s2 fault`：VM0 那一步的 3 行和这一步的 2 行（`0x2000000000`，vcpu=1）。没有 IOMMU、SError、卡住、停 vCPU 或 BLOCKED_IO 的行，所以原有的步骤里没有一处碰到过转发地址。
- 板上没有测修复前的 develop：在 develop 上这一步会让 VM1 的 vCPU1 永远 BLOCKED_IO，QEMU 上已经复现过。

## 已知缺口

- **静态实时 VM 在自己的窗口内照样转发**：静态 VM 的判定只看窗口，不看 `rt`。今天唯一的例子是 SVM 的 PMU 构建（`CONFIG_SVM_PMU` 把 VM1 设成实时 VM，同一个 VM1 也带着 `BOARD_VM1_FWD_WIN`）：它的 pmu 场景不访问这些地址，访问的话会等一个不存在的 DM。
- **x86 上未认领的 MMIO 访问停掉 vCPU**：x86 静态 VM 从不转发，端口读全 1、写丢弃；但 MMIO 在 NPF / EPT 违例时直接 park vCPU 并打印。x86 没有外部 abort 的等价物（#MC 或读全 1 都要另行设计），本片不做。
- **窗口和设备树的一致性靠两道测试串起来**：`stage2_build_test` 把窗口绑到 DM 布局，`guest_fdt_compare.py` 把 DM 布局绑到 VM1 的设备树；没有一道测试直接比较窗口和设备树。而且它只覆盖 virtio-mmio 节点和 HSM 探针：以后给 VM1 加别的种类的 DM 设备，漏加窗口不会被抓到。
- **窗口只有 2 个槽**：qemu_virt 的 VM1 正好用满。
- **ISV=0 的访问不转发**：DM 启动的 VM2 用 LDP 之类的指令访问 DM 的设备会拿到外部 abort，而不是转发；这是原有的不一致，本片没改。
