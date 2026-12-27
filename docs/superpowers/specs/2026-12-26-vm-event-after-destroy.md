# VM 被别的进程销毁后，新旧 DM 的收尾

- 状态：完成
- Jira：HV-8（追踪与安全）

## 问题

`hsm.ko` 每个 vmid 只允许一个电源事件注册（SETUP_VM_EVENT_FD）。
DM A 正在跑 VM2 时，另一个进程销毁或重置了 VM2：A 不知道，继续占着注册；新的 DM B 注册得到 EBUSY，只打一行日志就继续。
VM2 关机后 B 收不到事件，不退出，VM2 停在 paused，内存页仍被 pin。QEMU 上能稳定复现（RT DM + `hsm_fuzz` 随机重置 VM2）。

## 方案

1. 先查清：DESTROY 已经释放该 VM 的 ioeventfd / irqfd / memseg，为什么不释放事件注册；谁有权让它失效。
2. 倾向：销毁一个 VM 就结束它的所有注册，并通知原持有者"VM 没了"，让旧 DM 自己退出；新 DM 从干净状态开始。
3. DM 注册不到电源事件时不能静默继续：要么报错退出，要么有别的办法知道 VM 已关机。
4. 正常的 `--reclaim`、DM 重启、RESET 流程不变。

## 不做

- 限制 Service VM 的 root 销毁 VM：root 受信任。

## 验证

- 先有失败用例（QEMU，真实 DM），再修；两种架构的门禁与 RK3588 回归按切片流程。
- 顺带：门禁脚本等不到命令回复时，把客体串口的收发计数写进错误信息，用来区分控制台输出丢在客体里还是丢在外面。

## 谁持有什么

RED 的盘点（`rk3588-gates/vmevent/red/scope.md`），按修复后的代码更新：

| 状态 | 记在谁名下 | DM 退出或被杀（关 fd） | RESET | DESTROY 成功 | 卸载模块 |
|---|---|---|---|---|---|
| 电源事件注册 `vm_events[v]` | 注册它的 `file` | 释放 | 保留 | ~~保留~~ **结束：通知持有者一次，再清空**（本片） | 全部释放，不通知 |
| ioeventfd / irqfd | 注册它的 `file` | 释放该 fd 的 | 保留 | 释放，不管谁注册的 | 全部释放 |
| memseg（pin 住的客体 RAM） | VM | 保留（VM 可能还在跑） | 保留 | 释放 | 只释放已不存在的 VM 的 |
| 模块页 `mem_page` | VM | 保留 | 保留 | 释放 | VM 不存在才释放 |
| io_req 消费者 | `dm_file` | 脱离，等新 DM 接管 | 消费者在跑时 EBUSY | 消费者在跑时 EBUSY | 停线程；有欠账就保留页 |

各场景：
- **同一 DM 收到客体 RESET**：暂停、`vm_reset`、重新装载，注册保留。不变。
- **DM 被杀**：注册随 fd 释放，消费者脱离，memseg 留着。不变；`--reclaim` 靠"注册空着"判断 DM 已死。
- **`--reclaim`**：先注册（EBUSY 就是 DM 还活着，拒绝），ATTACH、暂停、服务欠着的请求、STOP，注销，最后销毁。它自己的 DESTROY 之前已注销，所以结束时找不到注册。不变。
- **卸载**：还有 fd 打开就卸不掉，所以卸载时没有活着的持有者。不变。
- **别的进程 DESTROY 一个没有消费者的 VM**（实时 VM，或 DM 在 CREATE 到 ATTACH 之间）：本片修的就是这一条。有消费者的 VM，别人的 DESTROY 会得到 EBUSY。

## 根因

DESTROY 释放了这个 VM 的 memseg、模块页和全部 ioeventfd / irqfd，唯独不释放电源事件注册。注册只在持有者关 fd 或卸载模块时消失。
hypervisor 的 lifeline 序号按 VM 槽位累加，DESTROY 和 CREATE 都不清零，`hsm_event_work_fn` 也只比较序号。所以旧注册在同一 vmid 的新 VM 上照样会被唤醒。

修复前（RED 的失败用例，`red/red2.log`）：

```mermaid
sequenceDiagram
    participant A as DM A（实时 VM2）
    participant X as 另一进程
    participant H as hsm.ko
    participant B as DM B（新 VM2）
    participant G as VM2 客体
    A->>H: CREATE、SET_MEMSEG、SETUP_VM_EVENT_FD（A 持有）
    X->>H: PAUSE、DESTROY vm2
    H-->>H: 释放 memseg 与 fds；注册仍是 A 的
    Note over A: A 在等一个没人会发的事件
    B->>H: CREATE、SET_MEMSEG
    B->>H: SETUP_VM_EVENT_FD → EBUSY
    Note over B: 只打一行 "no guest power events"，照常启动
    G->>H: poweroff（lifeline 序号 +1）
    H->>A: eventfd_signal（A 的旧注册）
    A->>H: PAUSE、DESTROY B 的 VM2（DESTROY 因 B 的消费者 EBUSY）
    Note over A: A 退出；VM2 停在 paused，B 的 32768 页仍被 pin
    Note over B: B 永远等不到事件
```

修复后：

```mermaid
sequenceDiagram
    participant A as DM A（实时 VM2）
    participant X as 另一进程
    participant H as hsm.ko
    participant B as DM B（新 VM2）
    A->>H: CREATE、SET_MEMSEG、SETUP_VM_EVENT_FD（A 持有）
    X->>H: PAUSE、DESTROY vm2
    H-->>H: 释放 memseg 与 fds；结束注册：通知 A 一次，清空
    H->>A: eventfd_signal
    A->>H: SETUP_VM_EVENT_FD(-1) → EINVAL
    Note over A: VM 已被别人销毁：不暂停、不复位、不销毁这个 vmid
    A->>A: 复位自己的设备，清零并解除映射客体 RAM，ESTALE 退出
    B->>H: CREATE、SET_MEMSEG、SETUP_VM_EVENT_FD → 0
    Note over B: 照常运行；客体关机后销毁 VM2 并退出
```

## 修复

**hsm.ko**（27f020fb）：
- VM_DESTROY 成功时（已经在释放 memseg、模块页和 fds 的地方，持 `c->lock` 和 `mem_lock`），`hsm_event_end` 结束这个 vmid 的注册：不管谁注册的，先通知一次，再清空，锁外 put eventfd。RESET 不动，DM 自己的重启流程靠它。
- SETUP_VM_EVENT_FD 也在 `mem_lock` 下执行，和 DESTROY 有序：持有者注销时还找得到自己的注册，就说明自它注册以来没有 DESTROY。

**DM**（b7db3a58，`devicemodel/core/launch.c`）：
- 注册被拒（EBUSY、ENODEV、eventfd 失败）时，DM 不再照常启动：打印原因，销毁刚建的 VM，在第一次 START 之前结束。
- 被 eventfd 唤醒后，先确认 VM 还是自己的（`vm_lost`）：注销自己的注册，再立即重新注册。
  - 注销回 0：VM 还是自己的，重新注册后照常处理事件。
  - 注销回 EINVAL 或 EPERM，或重新注册回 EBUSY：VM 已被别的进程销毁，这个 vmid 可能已经是别的 DM 的了。EBUSY 也可能是正在 `--reclaim`，它会结束这个 VM。
  - 别的错误：照"查询失败"结束这次启动。

### DM 怎么知道 VM 还是不是自己的，为什么不加 ABI

`hsm_uapi.h` 的语义写明：注册会随它的 VM 的 DESTROY 结束（不管谁销毁的），结束时通知一次；RESET 不结束它。于是对持有者来说，`fd = -1` 本身就是一次询问：
- 回 0：注册还在，自注册以来没有 DESTROY，VM 是自己的；
- 回 EINVAL：注册已经没了，销毁过；
- 回 EPERM：别的 file 已经注册了这个 vmid，同样是销毁过。

RED 推荐过另一种做法：给 `VM_QUERY` 加一个 flag，问"调用的 fd 还持有注册吗"，ABI minor +1。没有采用，理由如下：
- 现在的做法只用已有的 ioctl 和已有的错误码，不需要新的调用号或返回位，也就不需要按 ADR-0035 规则 1 加 minor。
- 旧的 `hsm.ko` 从不结束注册，DM 在它上面读到的永远是 0，于是把 VM 当成自己的。这正是修复前的行为，新 DM 配旧模块不会更坏。

## 丢了 VM 的 DM 放掉什么、不动什么

放掉的都只属于它自己：
- 关掉 eventfd；
- 复位自己的 virtio 设备，让它们放开客体 RAM；
- 如果客体已经启动过，把客体 RAM 清零，然后解除映射；
- 打一行 `dm: vmN destroyed by another process, its vmid left alone`，以 ESTALE 结束。

不动的：
- 这个 vmid：不 PAUSE、不 RESET、不 DESTROY。它可能已经是别的 DM 的了。
- 直通设备：那次 DESTROY 时 hypervisor 已经收回；USB 设备照旧在进程退出时释放。
- 实时 DM 也不走 `left` 分支，不会把一个已销毁的 VM 当作"仍在运行"留下。

## 剩下的窗口

> 2026-12-28 补：`vm_lost` 现在叫 `launch_lost`，注册提前到 CREATE 之后，START 之前和 `launch_stop` 里也会问。窗口的现状见 [DM 运行期间，VM 被别的进程改了状态](2026-12-28-dm-foreign-lifecycle.md)。

`vm_lost` 的 `ponytail:` 注释写明了上限。别处的一次 DESTROY 加 CREATE，如果正好落在下面两段时间里，DM 看不出来：
- 在"注销"与"重新注册"之间：新 DM 还没注册，它的注册会被拒（新 DM 结束），旧 DM 反而接管了它的 VM；
- 在这次回答与随后的暂停或复位之间。

这两段都是微秒级。同样这几微秒里，`--reclaim` 也会把这个 DM 当成已死。
真有 DM 这样竞争时，改由 HSM 在 PAUSE / RESET / DESTROY 上核对调用者的注册。

## 测试

- **集成**（`tests/integration/run_hsm_fuzz.py` 的 `vm_event_cases`，在随机运行之前，用真实 DM）：
  - destroyed：实时 DM 跑 VM2，另一个进程暂停并销毁 VM2，新 DM 再拉起 VM2。要求旧 DM 结束，新 DM 在客体关机时结束，VM2 为 EMPTY，pin 页回到基线。
  - refused：一个 fd 占着 VM2 的注册。被拒的 DM 要么带错误放弃，要么在关机时结束；两种都要求 VM2 EMPTY，pin 页回到基线。
- **`hsm_test`**：新增 `lc N`（读 VM 的生命周期状态）和 `event N`（占着 N 的注册直到收到信号）。
- **host**（`tests/host/vmmapi_test.c`）：让 `launch_boot` 走一个被销毁的 VM。唤醒后的注销回 EINVAL 或 EPERM、或重新注册回 EBUSY 时，启动以 ESTALE 结束，之后不再有 VM_RESET 或别的 ioctl，RAM 已解除映射；启动时被拒注册，什么也不启动，并销毁 VM。
- **控制台证据**：见下面一节。

RED 的结果（修复前，`red/red2.log`）：
- destroyed：旧 DM 10 s 后仍活着，FAIL；新 DM 打出 `no guest power events: Device or resource busy`，关机后 30 s 不退出，FAIL；VM2 停在 lc 2，多 32768 页被 pin，FAIL。
- refused：同样 EBUSY，照常启动，关机后不退出，FAIL。

GREEN（`rk3588-gates/vmevent/green/`，D 上）：
- `make test-hsm-fuzz`（seed 1，60 s）：两个情形的每一步都 ok，refused 走的是"带错误放弃"那条出路。随机运行与其余检查都通过，`kmsg: 1361 records 0 gaps`，rc=0（`hsm-fuzz.log`）。
- `make test-linux`：`Linux XVM PASS`，rc=0。`make test-x86-linux`：`x86 Linux PASS (SVM)`，rc=0。`make test-x86-dm`：`x86 DM PASS`，rc=0。
- `make host-test`：三个提交各一次，每次 rc=0、101 个 PASS、0 个 FAIL，DM 两种架构构建无告警（`host-test-per-commit.txt`）。`vmmapi PASS (171 assertions)`。

### 变异

- mut1：去掉 DESTROY 里的 `hsm_event_end`，用变异的 hsm.ko 跑 `test-hsm-fuzz`。结果是 `destroyed: the DM whose VM was destroyed ends FAIL`，rc=2（`mut1-hsm-fuzz.log`）。
- `green/mutants.py` 还定义了四个 DM 变异，用 `vmmapi_test` 判定：
  - M3：被拒注册后照常继续；
  - M4：唤醒后不询问；
  - M5：询问后不重新注册；
  - M6：丢了 VM 后仍销毁 vmid。

  结果：四个都被 `vmmapi_test` 抓到。这来自 GREEN 的报告，`green/` 里没有这份日志。

### 镜像

两种架构的门禁 initramfs 都重新固定：arm64 `2e33c0f7`，x86 `b0235fc2`（x86 内层 cpio `2fd849ac`）。Image `b18aec3a` 和 bzImage `e3b64320` 不变。
其中的 hsm.ko 是 arm64 `8dc6c506`、x86 `3d1cd60c`；hyper-dm 是 arm64 `0a239732`、x86 `139b625a`；hsm_test 是 arm64 `3e17b7fe`、x86 `a0b9fcf5`。
评审后两个 `*.sha256` 不变。hsm.ko、arm64 的 hyper-dm 和两份 hsm_test 都已从 initramfs 里取出核对；x86 的 hyper-dm 在内层 cpio 里，没有核对。

2026-12-28 补：两份 initramfs 又换过，arm64 `b362bfb2`、x86 `12e45d38`，只换 `hyper-dm`，见 [DM 运行期间，VM 被别的进程改了状态](2026-12-28-dm-foreign-lifecycle.md)。

## 控制台证据

hsmfuzz 门禁的 `test-x86-linux` SVM 有一次失败：VM2 一次命令回复里少了 `GATE_167_END:0` 那一行（16 字节），提示符照常回来；重跑两次都通过（`rk3588-gates/conburst/diag.md`）。
诊断逐段排查了这条路径：读者、QEMU 16550 到 stdio、hypervisor 的 print / uart、vuart TX、x86 PIO 分发、客体 8250。都不会整行丢 16 字节。唯一可能的是客体的 tty / shell 层，但没有找到触发它的东西。
在 D 上试了 840 次，一次也没复现：安静和加噪声各 300 次加 3000 行编号行，再两轮各 120 次原命令。

所以这一片只加一个证据工具，没有修：命令回复开始了却等不到 END 时，门禁读一次客体串口的 tx / rx 计数，附进超时错误。超时照样算失败。下次再出现时，这个计数能分出这一行是丢在客体里，还是丢在客体之后。
parser 的 self-test 覆盖了两条路径：已经开始的回复附上计数，没开始的不附。x86 门禁用的是同一个类。

## 结果

提交（在 vgicfuzz 的 ad2ae3cd 上，评审之后；GREEN 的运行在评审前、基于 2622cb10 的 b37ecc33、8b3b0b4f、01044718 上）：
- `27f020fb [guest][fix] hsm: end a VM's event registration with its destroy`
- `b7db3a58 [device_virt][fix] dm: give up a VM destroyed by another process`
- `e5986928 [tests][test] hsm: VM events after another process destroys the VM`

- D：与前两片叠在一起跑一轮，两种架构全套通过：`make test`、`make test-linux` ×3、`make test-hsm-fuzz`、`make test-x86`、x86 DM 与 x86 Linux 门禁（SVM、VMX）、30 分钟 soak、`dm_tee`，每个提交的 host-test 都是 101 PASS。
  新用例全部通过；x86 Linux 门禁三次都没有再丢控制台输出。
- RK3588（1 次上电）：Linux 回归通过。板上重做了当初卡住的场景：实时 DM 运行 VM2 时把它销毁，旧 DM 立即退出（rc=1）；
  新 DM 启动 VM2，关机后以 0 退出，pin 的页回到 0，没有再剩下那 8 页。
- 独立评审：PASS。一个 Minor：两个情形里有两处检查只看 DM 退出了，不看为什么退出。已并入：现在要求旧 DM 打出 `destroyed by another process` 并以 rc=1 结束，被拒的 DM 打出 `no guest power events: Device or resource busy` 并以 rc=1 结束。几处小问题也已并入（`vmmapi_test` 加了 20 s 的 alarm；`vm_lost` 的注释写明 `--reclaim` 误判时要再跑一次）。评审后的版本没有重跑上面的 GREEN 日志。

## 已知缺口

1. **别的进程 RESET 实时 VM**：A 收不到任何事件。之后 A 收到 SIGTERM 时走 `left` 分支，CREATED 的 VM 连同 pin 住的页一直留着，要靠 `--reclaim` 收拾。范围锁之外。
   （2026-12-28 补：收尾已修，SIGTERM 时 CREATED 的 VM 会被销毁、页被释放；RESET 当时仍没有通知。同时修了更重的一处：装载内核期间 VM 被换掉，旧 DM 会启动或销毁新 VM。见 [DM 运行期间，VM 被别的进程改了状态](2026-12-28-dm-foreign-lifecycle.md)。）
2. **只靠读代码的路径**：
   - `vm_lost` 的 EPERM 与重新注册 EBUSY 两种回答（host 测试覆盖，QEMU 上没有走到）；
   - 注册在别的方式下丢失；
   - "剩下的窗口"那两段时间。
3. **板上那 8 页**：hsmfuzz 上板第 2 次运行（`rk3588-gates/hsmfuzz/board/sum`）。fuzz 之前有一个活着的实时 DM 占着 32768 页，fuzz 之后剩 8 页，`clean: vm2 lc 0`。按代码，它们不该在 hsm 名下（RED §4），QEMU 上同样的组合是 0 页，属于谁没有查清。同一次运行里，之后拉起的 VM2 关机后 DM 不退出、VM2 停在 paused，这正是本片修掉的缺陷。下次上板按 RED §4 的方法查：先 `rmmod hsm` 看 pin 数是否归零，同时检查旧实时 DM 是否还活着。
   （2026-12-28 补：很可能是读数滞后，不是泄漏。pin 计数按 CPU 记，约 1 s 才汇总，板上脚本立刻就读；QEMU 上同样的读法有 -14 到 17 的偏差，先读 `/proc/sys/vm/stat_refresh` 后都是 0。板上没有验证。见[调试记录](../../debug/2026-12-28-dm-acts-on-anothers-vm.md)。）
4. **没有 upcall 线的 Service VM 拉不起 DM 的 VM**：注册回 ENODEV 时，DM 现在会放弃启动，以前是照常启动、收不到电源事件。这是有意的：没有电源事件，DM 就不知道客体什么时候关机（读代码；门禁配置都有 upcall 线）。
