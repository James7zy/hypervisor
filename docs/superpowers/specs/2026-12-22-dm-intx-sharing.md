# DM：多个 INTx 设备共用一条中断线（ARM64 与 x86）

状态：完成（结果见文末）。Jira：HV-6（Device Model 与 HSM）。

## 背景

`pci_lintr_request`（`devicemodel/core/pci_core.c`）只给每条线一个 INTx 设备：
一条线上已经有设备时，后来的设备拿到 `-EBUSY`。

- ARM64 的 VM2 有 4 条 INTx 线（SPI 3–6，`GUEST_PCI_SPIS`）。x86 也有 4 条（GSI 16–19，`GUEST_PCI_GSIS`）。
- 线按 `(slot + pin) % 4` 轮转，所以相隔 4 个的 slot 落在同一条线上。
- 因此，一个 VM2 最多只能有 4 个 INTx 设备。x86 的 DM gate 为此把设备分到两个 VM2 上（architecture-x86「H-290」修订），
  `ponytail:` 注释写明了重新设计的触发条件：出现第 5 个 INTx 设备时，按 ACRN pirq 的 assert 计数实现共享。
- 这是两个架构共用的 DM 代码，按 ARM > x86 的优先级先在 ARM 上验证。

## 设计

参考 ACRN `devicemodel/hw/pci/irq.c`：每条线一个 `active_count`，0→1 时拉高，1→0 时拉低。

1. **线的电平**：等于这条线上所有设备「`asserted` 且没有 Interrupt Disable」的逻辑或。只有这个或的结果改变时，
   才发 `vm_set_gsi_irq`（HIGH/LOW），或者写 irqfd。一个设备拉低时，只要同一条线上还有别的设备拉高，线就保持高电平。
2. **`pci_lintr_request`**：不再拒绝同一条线上的第二个设备。
3. **状态存放**：`driven` 不再记在设备上，改成按线记录。具体放在哪里（每条线一个小表，或者遍历 `pci_slots`），由实现决定，
   但必须满足这几条：
   - 拉高、拉低在同一条线上不会丢；
   - hypervisor 拒绝时（vCPU 全部关闭、复位期间）照旧在下一次变化时重试；
   - 计数器 `irqfds` 不变。
4. **irqfd（LEVEL）**：设备自己的 irqfd 照旧只用来拉高，只在线由低变高时写。拉低仍走 `SET_IRQLINE(LOW)`。
   同一条线上的第二个设备注册自己的 LEVEL irqfd 时，HSM 是否接受，由 RED 查清：
   - 如果拒绝，第二个设备就回退到 ioctl 拉高。代码里要写明这一点。
   - 如果接受，两个 irqfd 都只发 HIGH，没有冲突。
5. **不做**：
   - 不改 MSI/MSI-X；
   - 不改 hypervisor 的 vGIC/vIOAPIC：它们只看线电平，聚合在 DM 里做；
   - 不改 pin 的轮转规则；
   - 不改直通设备的 INTx。直通设备走 hypervisor 的 ptdev 路径，不经过 `pci_lintr_*`。如果它和模拟设备落在同一条线上，
     现有的拒绝规则保持不变，由 RED 确认是否存在这种情况。

## 设计模式

- 采用：组合电平就是 ACRN pirq 的计数或聚合，属于 Observer 的一种简化形态：线是被观察的对象，设备改变状态时，
  让线重新求一次电平。不新建抽象，只在 `pci_core.c` 内部实现。
- 放弃：
  - 每条线一个对象、带函数指针表：只有一种线，用不上；
  - Mediator：DM 里只有这一个地方需要它。

## 验证

- **RED**：在 ARM 的 test-linux（DM 启动的 VM2）里，把两个 INTx 设备放到同一条线上，比如相隔 4 个的 slot。
  在 develop 上应该看到第二个设备被拒（`-EBUSY`），或者 VM2 起不来。
  GREEN 之后，两个设备的中断都要能工作：guest `/proc/interrupts` 里共用的那一行计数增长，两个设备的 I/O 都完成。
  在 x86 的 DM gate 上做同样的证明，具体形式由 RED 选，最小的就行。
- **host-test**：线电平聚合是纯逻辑，至少用一张表覆盖这些情况：
  - 两个设备交替拉高、拉低；
  - Interrupt Disable；
  - 拒绝后重试；
  - irqfd 只在线由低变高时写。
- 关卡②：常规的 8 项。

## RED 修正（2026-12-22）

- **ARM 优先的前提不成立**：arm64 DM 里没有设备调用 `pci_lintr_request`，所以 ARM 上没有可以共用一条线的 INTx 设备。
  - virtio 设备走 virtio-mmio，`virtio_pci.c` 只在 `DM_X86_SRCS` 里编译。
  - xhci 和 ivshmem 用 MSI-X（arm64 的 `pci_msix_supported()` 返回 true）。
  
  所以 RED 放在 x86 上：test-x86-linux 的第二个 VM2，也就是 spec 背景里说的分成两个 VM2 的那个 gate。
  - DM 在原来的 `--vinput --vi2c --vgpio` 前面加上 `--vcon --vrnd`，这样 slot 1–5 上有 5 个 INTx 设备，console（slot 1）和 GPIO（slot 5）共用 GSI 17。
  - 共享代码在 ARM 侧只由 host-test 和 arm64 DM 构建覆盖，ARM 照常跑 test-linux 回归。
- **(a)** HSM 接受同一条 GSI 上的第二个 LEVEL irqfd：只有同一个 eventfd 重复注册才拒绝，每个 VM 最多 8 个注册。设计第 4 条里的回退不需要。
- **(b)** 直通 INTx 不会和模拟设备落在同一条线上：
  - DM 只在 `--launch-test`，或 `--kernel` 加 `--rtvm` 时允许 `--pt`，而 rtvm 拒绝所有模拟设备；
  - hypervisor 的 `virq_set_level` 也会检查线的所有者。
- **(c)** hypervisor 每条线只记一位 `asserted`：HIGH、HIGH、LOW 之后线是低电平。所以必须在 DM 里求或。
- **(d)** `xhci.c:243` 只读设备自己的 `asserted`，不用改。但 `xhci.c:10` 的注释还写着第二个 INTx 设备会被拒，需要更新。
- **gate 杀不掉变异体**：去掉求或、去掉重试、每次 assert 都写 irqfd，这三个变异体都由 host 表格杀掉（`pci_core_test.c` 的 `shared_line`，33 行），
  gate 一个也杀不掉。原因：
  - Linux 在共享线上会调用每个 handler，每个 handler 读自己的 ISR，一次错误的 LOW 会被下一次 assert 修复；
  - gate 里从来不出现拒绝；
  - 线已经是高电平时，多一次 HIGH 没有任何效果。
  
  所以 gate 证明的是「共享可以工作」，而这三个不变量由 host 表格守护。
- **镜像**：gate 需要新的 x86 DM（initramfs 里的 `bin/hyper-dm`），由 GREEN 按换镜像的流程替换。
  RED 准备的候选镜像是 hv-artifacts/intx/cand（5e4623de），用的是原型构建的 DM，只供参考。

## 结果

- **提交**：
    - RED 测试 `466776f2`（12-22 00:17，由 `d89e9806` 起经多次 amend）。
    - GREEN：feat `80377841`、test `a3544fd0`（00:36–00:39），门禁跑在这一版上。
    - 最终 test `fb5cedd8`（01:26），折入了审查的 M1。feat 不变。
- **日志**：`hv-artifacts/rk3588-gates/intx/`（`red/`、`gate/`）。
- **RED**（`red/`）：
    - arm64 的 DM 里没有 INTx 设备，所以 RED 放在 x86 上：test-x86-linux 的第二个 VM2。
    - develop 上的失败行是 `dm: vm2 gpio 0:1,3: Device or resource busy`（`red-svm.log`、`red-vmx.log`）。
    - 发现 (a)–(d) 见上面“RED 修正”。
    - **变异**：去掉求或、去掉重试、每次 assert 都写 irqfd，三个变异都只被 host 表格抓到（`host-m-*.log`：`pci_core FAIL`）。它们的 gate 运行都通过（`m-or-svm`、`m-or-vmx`、`m-fd-svm`、`m-retry-svm` 都是 PASS）。gate 为什么抓不到，原因见“RED 修正”。
    - 另有一次加压的 `m-or-svm-stress.log` 在 GATE_127 超时（rc=2）。原因是那份加压草稿脚本调用了 busybox 里没有的 `touch`（日志：`/bin/sh: touch: not found`），是脚本错误，不是变异体造成的，所以不算 gate 抓到了这个变异。
- **GREEN**：
    - 线的求或放在 `pci_core.c`：`on_line` 判断设备在不在这条线上，`line_level` 求这条线的电平，`line_driven` 把整条线的 `driven` 一起更新。
    - 只用 INTA，有一条 `shortcut:`：每个设备都是单功能、只用 INTA；要用 INTB–D 时再给它们各自的线。
    - feat 带上了 RED 对 host 测试的两处改动（去掉旧的 `-EBUSY` 预期，在 `pci_core_test.c` 和 `virtio_pci_test.c` 里），所以 feat 单独也能通过 host-test。
    - `xhci.c` 里过时的注释也一并改了。
- **换镜像**：
    - x86 门禁的 initramfs 从 `e9033600` 换成 `d275c4ec`，pin 随 test 提交一起改。
    - 逐个成员对比，只有外层的 `bin/hyper-dm` 变了（`0fc39618` → `eb032f58`）。
    - 本机的备份是 `hv-artifacts/archive/linux-gate-backup/x86-initramfs.cpio.gz.pre-intxdm`（sha `e9033600…`）。D 上的备份据协调者已做，我没有核对。
    - **arm64 的镜像没有换（协调者的决定）**：arm64 上没有 INTx 设备，改动的代码从不被调用，所以 `test-linux` 只覆盖 hypervisor 和测试代码。ARM 有了第一个 INTx 设备时，再换 arm64 的 DM。
- **审查**：PASS，有几个 nit。
    - **没有并发竞争**：所有拉线的路径都跑在 DM 唯一的 ppoll 循环上，blk worker 只做 I/O。
    - **M1**：加了一行测试，覆盖设备加入一条已经是高电平的线。
    - **审查方的变异**：7 个，抓到 5 个，1 个等价；“加入时复制电平”那个在 M1 之后被抓到。
    - **没有采纳**的一个 nit：不可达的错误分支。返回 int 作为接口保留。
- **门禁**（`a3544fd0`，`gate/sum`）：12/12 rc=0。验收 5 项（xlin vmx ×2、svm ×2，`test-linux`），关卡② 7 项。

```
head a3544fd0 make X86=vmx test-x86-linux rc=0 time=198s [on-D-s0]
head a3544fd0 make test-x86-linux rc=0 time=328s [on-D-s1]
head a3544fd0 make test-x86-linux rc=0 time=308s [on-D-s0]
head a3544fd0 make X86=vmx test-x86-linux rc=0 time=162s [on-D-s0]
head a3544fd0 make test-linux rc=0 time=345s [on-D-s1]
head a3544fd0 make test-x86 rc=0 time=124s [on-D-s1]
head a3544fd0 make test rc=0 time=839s [on-D-s0]
head a3544fd0 make host-test rc=0 time=9s [local]
head a3544fd0 rk3588 build rc=0 time=6s [local]
head a3544fd0 make X86=vmx test-x86 rc=0 time=114s [on-D-s0]
head a3544fd0 make test-x86-dm rc=0 time=322s [on-D-s1]
head a3544fd0 make X86=vmx test-x86-dm rc=0 time=288s [on-D-s0]
```

  - **共用 GSI 17 的那一步**：`VM2 GSI 17 shared by its console (00:01.0, virtio0) and GPIO (00:05.0, virtio4): 200 hvc0 lines echoed during N GPIO reads, the row A -> B, nothing unhandled`。

| 运行 | GPIO 读次数 | GSI 17 那一行的计数 |
|---|---|---|
| svm xlin #1 | 67 | 25 → 415 |
| svm xlin #2 | 93 | 26 → 518 |
| vmx xlin #1 | 685 | 26 → 2874 |
| vmx xlin #2 | 723 | 26 → 3027 |

    - transcript 里 `nobody cared` 和 `spurious` 都是 0 次。
  - **第二个 VM2 的重新编号**（与 nmi 门禁的同一步对比）：

| 设备 | 之前 | 之后 |
|---|---|---|
| console | — | 00:01.0，GSI 17，virtio0 |
| rng | — | 00:02.0，GSI 18，virtio1 |
| input | 00:01.0，GSI 17，virtio0 | 00:03.0，GSI 19，virtio2 |
| I2C | 00:02.0，GSI 18，virtio1 | 00:04.0，GSI 16，virtio3 |
| GPIO | 00:03.0，GSI 19，virtio2 | 00:05.0，GSI 17，virtio4 |

  - **其余**：
      - `make test` 58 项 ALL PASS；
      - `test-linux` 报 `Linux XVM PASS`；
      - `test-x86`：svm 13 项、vmx 11 项通过；
      - x86-dm 两个后端都通过；
      - host-test 的 `pci_core` 175 条断言；
      - rk3588 构建通过。
  - **SR-IOV**：svm x86-dm 的 VF 有 36 次 AMD-Vi 中断，比之前的 28–34 略高（之前的范围据协调者）。这个数取决于时序。
- **`fb5cedd8` 只改了 `tests/host/pci_core_test.c`**，所以门禁结果沿用。另外跑了 host-test，180 条断言（据协调者；我没有找到这次的日志）。
- **已知缺口**：
    - INTB–INTD 没有用上。
    - vm_reset 时不清 `driven`。这是既有问题，靠写 status 0 重新同步。
    - arm64 没有 INTx 设备，这段代码在那里不会运行。
