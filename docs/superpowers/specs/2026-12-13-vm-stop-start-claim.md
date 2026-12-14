# guest 停机与兄弟 vCPU 启动的竞争

- 来源：`vm_lifecycle.c` 中 `vm_guest_stop` 的 `shortcut:`——已经过了 OFF 检查的 CPU_ON / SIPI 能把刚被停掉的
  vCPU 重新启动，它在一个 Service VM 已被告知"已停止"的 VM 里继续运行。每 VM 至多 4 个 vCPU 之后
  （[每 VM 的 vCPU 数](2026-12-13-per-vm-vcpu-count.md) 切片 2）启动方先认领目标（`vcpu.on_claim`），
  这条缺口可以用同一个认领关上。Jira 无对应 issue（不新建），进展记到 HV-143。
- 风险：中（R2）。改的是 guest 停机路径与 PSCI CPU_ON / x86 SIPI 的入口，三者都在 vCPU 生命周期上。
- 时间盒：2026-12-13 至 2026-12-14（一天）。到期未完成的部分记为已知缺口。
- 状态：完成（2026-12-13）。

## 背景与决定

`vm_guest_stop` 把每个 vCPU 置 OFF，只 kick 正在 guest 里运行的兄弟。兄弟 S 可能正在 EL2 处理 CPU_ON：
它读到目标 T 为 OFF、写 T 的启动寄存器、把 T 置 ON_PENDING。如果停机方先处理 T（T 本来就是 OFF，什么也不变），
S 随后把 T 置 ON_PENDING，T 就在停机之后被启动。Service VM 收到的 lifeline 说 VM 已停，`stopped()` 却不成立，
reset / destroy 一直返回 EBUSY。

决定：每 VM 加一个 `stopping` 标志，停机方在认领下停每个 vCPU。

- `vm_guest_stop` 先置 `m->stopping = 1`，再对每个 vCPU：CAS 取得 `on_claim`（被占就自旋等待），置 OFF（需要时
  kick），释放认领。
- CPU_ON（`vpsci.c`）与 SIPI（`vintr.c` 的 `start_ap`）取得认领后先看 `stopping`：已置位就释放认领并拒绝
  （PSCI 返回 INTERNAL_FAILURE，DEN0022 中 CPU_ON 的合法返回值；SIPI 丢弃）。
- `vcpus_off`（create / reset / destroy 共用）清除标志：VM 的 vCPU 重新开始。

为什么正确：`on_claim` 上的 RMW 全序。启动方的 CAS 若排在停机方对 T 的认领之前，停机方等它释放，此时 T 已是
ON_PENDING，随后被置 OFF；若排在之后，它读到的 0 来自停机方的释放写（或更晚的、同样先与之同步的写），
acquire 与 release 同步，`stopping = 1` 对它可见。停机方必须用 CAS 而不是只读 `on_claim`：只读时两边是
"先写后读"的 store-buffer 形态，可能都看不到对方。

自旋有界：启动方持有认领时写寄存器、推进状态，入队在释放之后。x86 的 `start_ap` 持有认领期间还会取叶子锁
（vLAPIC 的 `lt->lock`、目标 pCPU 的定时器队列锁）并可能打一行 printk（`print_lock` 加串口轮询），所以等待可能
长到一行控制台输出，但不会死锁：`vm_guest_stop` 的调用方都不持有这些锁，这也是它的调用约束。停机方自己的
vCPU 是 RUNNING，别人认领它只会立刻看到非 OFF 并释放；两个兄弟同时停机时，每方同一时刻只持有一个认领，
不会循环等待。

设计模式：沿用切片 2 的认领（一个 CAS 字段），不引入新锁或新状态。不采用"在 `vcpu_state` 里加一个 STOPPING
状态"（State）：那要改状态表和所有迁移的调用方，而问题只在启动入口这一处。

## 设计

| 位置 | 改动 |
|---|---|
| `include/vm.h` | `struct vm` 加 `u32 stopping`；`on_claim` 的注释写明停机也持有它 |
| `common/vm/vm_lifecycle.c` | `vm_guest_stop` 置标志、逐个在认领下停 vCPU；`vcpus_off` 清标志；删去 `shortcut:` |
| `arch/arm64/vmexit/vpsci.c` | CPU_ON 取得认领后查标志 |
| `arch/x86/common/vintr.c` | `start_ap` 取得认领后查标志 |

## 验证

- host：`vpsci_test` 中 stopping 时 CPU_ON 返回 INTERNAL_FAILURE，目标不变、认领已释放；`vm_lifecycle_test`
  中停机后标志置位、认领全部释放，reset 后标志清除；另起一个线程停机，主线程先持有 vCPU1 的认领，确认停机方
  在等待，再把 vCPU1 置 ON_PENDING 并释放，停机完成后 vCPU1 为 OFF。
- 变异 6 个全部被杀：不置标志、停机不认领、停机不释放、`vcpus_off` 不清标志、CPU_ON 不查标志、CPU_ON 拒绝时
  不释放。
- 门禁 `gates.sh` 六项。

## 不做

- x86 的 `start_ap` 不在 host 构建中，只由 x86 QEMU 门禁覆盖（2 vCPU，不触发竞争）。
- 真实并发下的竞争窗口没有 QEMU 场景能稳定复现，只有 host 的线程测试。
