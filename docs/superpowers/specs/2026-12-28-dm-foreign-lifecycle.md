# DM 运行期间，VM 被别的进程改了状态

- 日期：2026-12-28　状态：完成
- Jira：HV-8（追踪与安全）
- 调试记录：[旧 DM 启动或销毁了别人的 VM](../../debug/2026-12-28-dm-acts-on-anothers-vm.md)
- 前置：[VM 被别的进程销毁之后](2026-12-26-vm-event-after-destroy.md)（下称"前一片"）

## 结论

- **旧 DM 能动到不属于它的 VM。** 前一片只在运行期被唤醒时核对归属；装载内核期间和失败收尾时没有核对。QEMU 上已复现两种：旧 DM 销毁新 VM、启动新 VM。
- 实时 VM 被别人 RESET 后，SIGTERM 会留下 CREATED 的 VM 和 32768 个 pin 页。已复现。
- 三处都只改 DM，主要在 `devicemodel/core/launch.c`。**不改 `hsm.ko`、hypervisor 和 ioctl ABI。**
- 前一片缺口 3（板上 8 页）大概率是读数滞后，不是泄漏，见"板上那 8 页"。
- L1、L4 不做，理由见"不做"。

调用者都是 root，这不是安全边界。要修的理由是运维误操作的后果落在无辜的一方：被毁的是新 DM 的 VM。

## 别的进程的操作对运行中的 DM 有什么影响（修复前）

"实测"指 2026-12-27 在 D 上用当前门禁镜像跑的实验（`rk3588-gates/vmforeign/arch/exp1.log`，脚本 `exp.py`，括号内是用例号），其余为读代码。
普通 DM 从 ATTACH 到 STOP 都有 io_req 消费者，HSM 此时拒绝 RESET / DESTROY；实时 DM 从不 ATTACH，没有这层保护。

| 别的进程做 | 普通 DM（消费者在跑） | 实时 DM（运行中） | 两种 DM 都一样：CREATE 之后、START 之前（装载中） |
|---|---|---|---|
| PAUSE | 不知道，VM 停住。SIGTERM 后 VM 销毁、不留页，但误报 `pause: Device or resource busy`，rc=1（实测 E5）。若刚 PAUSE、还没静默，DESTROY 会 EBUSY，VM 和页留下 | 不知道。SIGTERM 后按"仍在运行"留下，页仍被 pin；可以 RESUME 或 `--reclaim`，合理 | EINVAL |
| RESUME | 无害；若落在 DM 自己的"暂停→销毁"之间，DESTROY 会 EBUSY，VM 留下 | 同左 | EINVAL |
| RESET（须先 PAUSE） | EBUSY（实测 E5） | **不知道。SIGTERM 后留下 lc 1 和 32768 页，还打印 `left running`、rc=0（实测 E3）→ D2** | EINVAL |
| START | EINVAL | EINVAL；RESET 之后可以成功，客体在旧 RAM 上重启，DM 不知道 | **成功，客体在没装好的 RAM 上跑；DM 失败退出时不暂停就销毁，EBUSY，留下运行中的 VM 和 32768 页（实测 E2）→ D3** |
| DESTROY | EBUSY（实测 E5） | 立即知道，ESTALE 退出（前一片） | **通知被 `dm_drain_event` 丢掉，DM 不知道 → D1** |
| DESTROY 再 CREATE 同一 vmid | 不可能 | 立即知道，不碰新 VM（前一片） | **DM 销毁或启动别人的 VM（实测 E1、E4）→ D1** |
| UNSET_MEMSEG | 须先 PAUSE。客体之后访问 RAM 会 fault，伤的是这个 VM。页在 hypervisor 撤掉映射后才 unpin，DM 自己的映射照样有效 | 同左 | 成功，客体启动即 fault；DM 正常收尾 |
| 那个进程中途被杀 | 留在它做到的那一步，等于上面对应的行。它若只 CREATE 就死了，VM 没有 DM，用 `--reclaim` | 同左 | 同左 |

其他资源：
- ioeventfd / irqfd / 电源事件注册：DESTROY 时全部释放，关 fd 时释放自己的，没有残留。
- io_req 页：由 hypervisor 持有，HSM 只做映射，STOP 时解除。
- **写新 VM 的 RAM**：不会。DM 只写自己的匿名映射；新 VM 的 RAM 是新 DM 的页。唯一的交叉是下面"剩下的窗口"第 1 条。

## 缺陷

行号是修复前 a0a6c22b 的 `launch.c`。

**D1（中）：旧 DM 销毁或启动别人的 VM。**
- `launch.c:401`：`guest_load` 之后的 `dm_drain_event(evfd)` 把"VM 已销毁"的通知也清掉了，随后 ATTACH（:406）、START（:410）都不核对归属。E4：旧 DM 打出 `started`，把别人刚 CREATE、还没有 RAM 的 VM 启动了，并一直占着它。
- `launch.c:395`、`:397` 的 `break` 之后，`:476` 丢弃注销的返回值，再由 `launch_stop`（:157）无条件 DESTROY。E1：装载失败的旧 DM 把别人的 VM 从 lc 1 销毁成 lc 0，自己打印 `vm2 destroyed`。
- `launch.c:119`、`:124`、`:136`：注册在 `launch_create` 返回之后才做（:385），CREATE 到注册之间（含 128 MB 预先缺页）没有任何通知，失败时同样无条件 DESTROY。
- 窗口就是装载时间，不是微秒级；内核放在慢存储上时可以很长。DM 自己处理客体 reset、重新装载时也有同一个窗口。

**D2（低）：实时 VM 被 RESET 后，SIGTERM 留下 VM 和页。** `launch.c:431` 只看"收到信号且是实时"就走 `left`，不看 VM 是否还在运行。

**D3（低）：收尾按 `ran` 而不是按 VM 的实际状态决定是否暂停。** `launch_stop`（:146）：
- 别人启动的（`ran=0`）不暂停，DESTROY 得 EBUSY，VM 和页留下（E2）；
- 别人已暂停的，PAUSE 得 EBUSY，于是跳过等静默并误报失败（E5）。

```mermaid
sequenceDiagram
    participant A as 旧 DM A
    participant H as hsm.ko
    participant X as 另一进程
    participant B as 新 VM（同一 vmid）
    A->>H: CREATE、SET_MEMSEG、SETUP_VM_EVENT_FD
    Note over A: guest_load：读内核（窗口）
    X->>H: DESTROY vm2
    H-->>A: 结束注册，eventfd 通知一次
    X->>H: CREATE vm2
    H-->>B: lc 1
    alt 现在，装载成功
        A->>A: dm_drain_event：通知被丢掉
        A->>H: START vm2
        H-->>B: 没有 RAM 就被启动（E4）
    else 现在，装载失败
        A->>H: SETUP_VM_EVENT_FD(-1) 得 EINVAL，被忽略
        A->>H: DESTROY vm2
        H-->>B: 被销毁（E1）
    else 修复后，两种情况都一样
        A->>H: SETUP_VM_EVENT_FD(-1) 得 EINVAL
        Note over A: 不碰这个 vmid，放掉自己的 RAM，ESTALE 退出
    end
```

## 修复

沿用前一片的办法：注销自己的注册就是一次询问，EINVAL / EPERM 表示 VM 已不是自己的（`launch_lost`，前一片叫 `vm_lost`）。补上没问的地方：

1. **注册提前**：`launch_create` 在 `vm_create` 成功后立刻注册，早于亲和性、内存和设备。eventfd 记在 `vmctx.evfd`，0 表示没有注册。
2. **START 之前问一次**：`dm_drain_event` 之后、ATTACH 和 START 之前。arm64 的 `launch_test` 在 START 之前也问。
3. **`launch_stop` 是唯一调用 `vm_destroy` 的地方**，顺序固定为：
   1. 问（`launch_lost`）；
   2. 按状态暂停并等静默；
   3. `virtio_reset_all`；
   4. 注销，回 EINVAL / EPERM 也算丢了；
   5. 紧接着 DESTROY。

   丢了 VM 就不暂停、不销毁，只放掉自己的设备和 RAM，打印前一片的那行日志，以 ESTALE 结束。`launch_create` 的失败路径、`launch_test` 和 `--reclaim` 都走这里。
4. **按状态暂停**（`pause_started`）：查 `VM_QUERY`，STARTED 且未暂停才 PAUSE，STARTED 就等静默，其余不动。`ran` 参数删掉；`--reclaim` 共用它。
5. **留下实时 VM 的条件**：收到信号后**先问归属，再查状态**。仍是自己的而且 STARTED 才留下（含被别人暂停的）；CREATED 就销毁，rc 仍为 0。
   顺序反了，就会把别人已在运行的新 VM 当成自己的，打印 `left running`、以 0 退出。

6. **START 被拒时先应答再撤消费者**：VM 可能已被别人启动，并欠着一个 I/O 请求，这时撤不掉消费者，DESTROY 就会被拒。所以先问归属，仍是自己的就按状态暂停，再应答完请求、撤掉消费者（同 `--reclaim`），然后走 `launch_stop`。以前只撤消费者。
7. **客体重启也按状态暂停**：重启前的"暂停并等静默"与 `launch_stop` 共用 `quiesce`。以前是无条件 PAUSE，恰好被别人先暂停时得 EBUSY，VM2 被销毁而不是重启。

重新注册失败（不是 EBUSY）不等于丢了 VM：打印 `lifeline registration: ...`，VM 仍是自己的，照样销毁。

设计模式：不引入新结构。考虑过让 HSM 当"保护代理"，在生命周期调用上核对调用者的注册，放弃，理由见"不做"。

### 看得见的小变化

- 亲和性或内存被拒时，多打一行 `dm: vmN destroyed`；以前销毁了但不说。
- 电源事件注册被拒时，`no guest power events` 出现在 `created` 之前，而且不再先准备 RAM。
- 普通 VM 被别人暂停后收到 SIGTERM：不再误报 `pause:`，rc 从 1 变 0。
- 客体重启时 VM 恰好已被别人暂停：正常重启；以前是销毁。
- 实时 VM 已被别人换掉时收到 SIGTERM：不再打印 `left running`、rc=0，改为 `destroyed by another process, its vmid left alone`、rc=1。
- `--reclaim` 附着之后的状态查询失败，日志前缀由 `reclaim:` 变成 `pause:`；销毁前发现 VM 已换掉时，以同一行"丢了"的日志结束。

### 剩下的窗口

除第 4 条（会被发现，无害）外，都写在 `launch_lost` 的 `ponytail:` 注释里：

1. CREATE 之后、注册之前别人 DESTROY 再 CREATE：旧 DM 把新 VM 当成自己的。两个相邻的 ioctl 之间。
2. CREATE 之后、SET_MEMSEG、`pci_vm_created` 或 ASSIGN_DEVICE 之前换掉（含 128 MB 预先缺页）：旧 DM 的 RAM、PCI 窗口或设备进了新 VM。新 VM 的 DM 得 EBUSY 而退出并销毁它，要重跑一次；没有残留。
3. 注销与重新注册之间，以及每次回答与它所对应的那个 ioctl 之间：微秒级。这时 `--reclaim` 也会把这个 DM 当成已死。
4. `launch_stop` 等静默期间 VM 被换掉：第 4 步的注销会发现，不会销毁别人的。
5. 等静默之后、DESTROY 之前被别人 RESUME：DESTROY 得 EBUSY，VM 留下（读代码），用 `--reclaim`。
6. 客体重启时，等静默期间（最多 2 s）VM 被换掉：RESET 是询问之后的第二个 ioctl，新 VM 若正处于暂停，会被复位（读代码）。

## 不做

- **立刻发现别人的 RESET。** 需要 `hsm.ko` 在 RESET 时也通知注册者，这改变 `hsm_uapi.h` 写明的语义（"not VM_RESET"），要用户批准。收益只是让 DM 早一点退出；停掉 DM 时已能收干净，所以不值得。
- **HSM 核对生命周期调用的归属。** 能关掉微秒级窗口，但会改 ABI 语义，并挡住 `hsm_test vmop`、运维和 `--reclaim` 的合法用法。
- **L1（同一 VM 内的 ABA）。** 修复约 4 行，但只有同一 fd 多线程、又传坏指针时才触发，DM 是单线程 WAIT。下次改 `hsm.ko` 时顺带做。
- **L4（持 `mem_lock` 时 pin）。** 要 root 用 userfaultfd / FUSE 缓冲才触发，而且 pin 的等待应可被 SIGKILL 打断（读代码推断，未测）。把 pin 移出锁要重排全部错误路径，不值得。
- 限制 root；hypervisor 改动。

## 板上那 8 页

很可能是读数滞后，不是泄漏：`/proc/vmstat` 的 pin 计数按 CPU 记，约 1 s 才汇总，板上脚本在 fuzz 结束后立刻读。QEMU 上立刻读有 -14 到 17 的偏差，强制汇总后都是 0。**板上没有验证。**
数据见[调试记录](../../debug/2026-12-28-dm-acts-on-anothers-vm.md)。`foll_pins()` 现在先读一次 `/proc/sys/vm/stat_refresh`。

## 测试

集成用例是 `tests/integration/run_hsm_fuzz.py` 的 `foreign_cases`（`make test-hsm-fuzz`，在 `vm_event_cases` 之后、随机运行之前），用真实 DM。共 34 项检查，每次多花 20 s。它们不进 `make test` 和 `make test-linux`。

"RT" 指 `--cpu_affinity 3,2 --rtvm`；"装载中"用 FIFO 当内核，DM 停在 `open()`，测试打开 FIFO 就放它继续，装载以"不是普通文件"失败，不靠时间。VM2 的状态都在旧 DM 退出之后才读。

| # | 步骤 | 通过条件 | 修复前（`red/pinned-*.log`） |
|---|---|---|---|
| A1 | RT DM 装载中；别人 destroy、create；放开 FIFO | 旧 DM rc=1，说明 VM 已被别人销毁；新 VM 仍 lc 1 | 新 VM 被销毁，lc 0 |
| A2 | RT DM 装载中；别人 start；放开 FIFO | rc=1；lc 0；多出 0 页 | lc 2，32768 页 |
| A3 | RT DM 运行中；别人 pause、reset；SIGTERM | rc=0；没有 `left running`；lc 0；0 页 | `left running`，lc 1，32768 页 |
| A4 | RT DM 用真内核，SIGSTOP 在 START 之前；别人 destroy、create；SIGCONT | rc=1；没有 `started`；新 VM 仍 lc 1 | 新 VM 被启动，lc 2，旧 DM 不退出 |
| A5a | RT DM 运行中，SIGSTOP；别人 pause、destroy、create；SIGTERM、SIGCONT | rc=1，说明 VM 已被别人销毁；新 VM 仍 lc 1 | `left running`，rc=0 |
| A5b | 同 A5a，别人再 start | 同上，新 VM 仍 lc 2 | 同上 |
| A6 | 普通 DM 运行中；别人 pause；SIGTERM | rc=0；没有 `pause:`；lc 0；0 页 | 误报 `pause:`，rc 不为 0 |
| A7 | 对照：RT DM 没人打扰，SIGTERM | 仍 `left running` | 已在 `test-linux` 里，未改 |

- **A5 为什么要两例**：spec 原来只有 A5a，以为它能抓"先看状态、后问归属"。实际抓不到：新 VM 是 CREATED，写反的 DM 也不会留下它，而是走 `launch_stop`，在那里仍会问到。只有新 VM 已在运行（A5b）时，写反的 DM 才会把它当成自己的。
- **A4 防假通过**：SIGSTOP 之后日志已有 `started` 或 VM2 不是 lc 1，这次就不算，重试，3 次都太晚算失败。为了留出时间，ramdisk 补到 60 MB。

host（`tests/host/vmmapi_test.c` 的 `test_foreign`）：假 HSM 按生命周期记 VM 状态，消费者还在时拒绝 DESTROY。覆盖装载时丢失（EINVAL、EPERM、被别人注册），装载 / 亲和性 / 内存 / 设备失败时丢与没丢两种，注册早于亲和性与内存，收到信号时的 8 种状态，暂停途中丢失，START 被拒而 VM 已被别人启动（欠一个请求：先暂停、再应答、最后销毁一次），客体重启时 VM 已被别人暂停（启动 2 次、RESET 1 次、不再 PAUSE），`launch_test` 与 `--reclaim`。
原有 `launch_boot` 用例的 `VM_QUERY` 不带生命周期位，读起来等于 EMPTY，会让"没有 PAUSE"白白成立，也一并改了。`vmmapi_test` 从 173 条断言增到 237 条。

### 变异

- host（`green/r2/mutants.txt`）：16 个全部被 `vmmapi_test` 抓到，不改代码的对照通过。

  | 类别 | 变异 |
  |---|---|
  | 问归属 | START 前不问；出口不看注销的回答；出口从不问；`launch_test` 不问 |
  | 顺序 | 先看状态后问；同上再加出口不问 |
  | 暂停 | 恒不暂停；不管是否已暂停；对没启动的也暂停；不等静默 |
  | START 被拒、客体重启 | START 被拒后只撤消费者；同上但不暂停；重启时不管是否已暂停 |
  | 其他 | 留下实时 VM 时不看状态；重新注册失败当作丢失；注册被拒后留下 VM |

- QEMU（`red/mut-*.log`）："先看状态后问"只有 A5b 失败（1 项）；再让出口也不问，A1、A5a、A5b 失败（5 项）。

## 镜像

只换 `hyper-dm`：arm64 `d4a56e4e`，x86 `cc9e77a5`。`hsm.ko`、`hsm_test`、`hsm_fuzz` 和内核不变。

| 门禁 initramfs | 之前 | 现在 |
|---|---|---|
| arm64 | `2e33c0f7` | `b362bfb2` |
| x86 | `b0235fc2` | `12e45d38`（内层 cpio `e0ab4e55`） |

## 结果

提交（合入前叠在同批的 vGIC 修复 5aa38827 上；下面的 GREEN 跑在变基前内容相同的提交上，range-diff 一致）：
- `8fe02b41 [device_virt][fix] dm: never destroy or start another process's VM`
- `4079aa30 [device_virt][fix] dm: end VM2 by its state, not by what we did to it`
- `3f257b64 [tests][test] dm: VM2 changed by another process under its DM`

RED（`red/`）：现行镜像跑 3 次，每次同样 10 项失败；试验性修复跑 3 次，全部通过。

GREEN（`green/r2/`，D 上，候选镜像）：
- `make test-hsm-fuzz` ×3：rc=0，34 项都 ok，随机运行的内核记录 0 缺口。
- `make test-linux`：`Linux XVM PASS`，rc=0。`make test-x86-dm`（SVM）：`x86 DM PASS`，rc=0。
- `make host-test`：三个提交各一次，每次 109 行 PASS、0 个 FAIL。

关卡②：
- D 门禁（`rk3588-gates/stack3/gate/`，栈顶 3f257b64，QEMU 11.1.4，用上表的新 initramfs），全部 rc=0：
  - `make test`：1027 s。`make test-linux` ×2：都是 `Linux XVM PASS`。
  - `make test-hsm-fuzz`：`foreign_cases` 34 项都 ok，用时 20 s；随机运行的内核记录 0 缺口。
  - `make test-x86-linux` 和 `make test-x86-dm`：SVM、VMX 各一次。
  - `make test-soak`：1801 s，`SOAK PASS`。OP-TEE 的 `tee`、`dm_tee` 通过。
  - `make host-test`：109 行 PASS、0 个 FAIL，`vmmapi_test` 237 条断言；三个提交各自的构建和 host-test 也通过，0 个警告。
- RK3588（`rk3588-gates/stack3/board/board-stack3-linux-1.log`，1 次上电，`hyper-dm` `d4a56e4e`），开始时 0 页，通过：

  | 用例 | 旧 DM 退出后 |
  |---|---|
  | A1 | rc=1，报告 VM 已被别人销毁；新 VM 仍 lc 1；0 页 |
  | A2 | rc=1；lc 0；0 页 |
  | A3 | SIGTERM 之前 lc 1、32768 页；之后 rc=0，没有 `left running`，lc 0，0 页 |
  | A7 对照 | rc=0，`left running`，lc 2，32768 页；`--reclaim` 后 lc 0、0 页 |

  A4、A5a、A5b、A6 没有上板。`hsm_fuzz` 这次没有在板上跑，所以"那 8 页"的解释在板上仍未证实。

## 已知缺口

- 别人 RESET 或 PAUSE 之后，DM 要到自己被停掉才收拾；RESET 之后又 START 的实时 VM 会在旧 RAM 上跑，SIGTERM 后仍按"运行中"留下。
- 客体重启时，别的进程若已先 RESET 了 VM2，DM 的 VM_RESET 被拒，VM2 被销毁而不是重启，与以前一样（读代码）。
- "剩下的窗口"各条；L1、L4 仍开着。
- `foreign_cases` 只在 arm64 的 QEMU 上跑，板上只跑过 A1、A2、A3、A7；x86 的同一段代码只由 host 测试覆盖。
- START 被拒和客体重启这两条只有 host 测试，没有 QEMU 用例。
- UNSET_MEMSEG、RESUME 和"那个进程中途被杀"三行只靠读代码。
