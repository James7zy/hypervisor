# DM 意外退出后，新 DM 接管仍在运行的 VM

> 标题是最初的设想。最后做的是回收（B），不是接管（A），见「调查结论与决定」。

状态：完成（feat `a1b0a857`、test `03302caa`；门禁结果见[报告](../../reports/2026-12-24-dm-reclaim.md)）。最终做法是 `hyper-dm --vmid N --reclaim`：回收，不接管。Jira：HV-6（Device Model 与 HSM）。来源：ADR-0038 与 ADR-0040 的已知缺口。

## 问题

DM 被 SIGKILL 或崩溃后，VM 还在运行，RAM 仍被 HSM 固定。新 DM 能接管 io_req 消费者（ATTACH），但拿不回 VM 的 RAM，也没有原来的设备状态，只能销毁 VM。（更正见下：RAM 能拿回来，缺的是产品里的回收入口。）
生命周期事件的登记随旧 DM 的 fd 释放，之后的重启、关机事件也没人处理。

## 先核实（以当前代码为准，不以旧文档为准）

1. 缺口是否还在：今天 `kill -9` 掉 DM 之后，VM、HSM、hypervisor 各处于什么状态；同一个 vmid 再启动一个 DM 会得到什么。
2. 最小有用的做法是哪一种：
   - A：完整接管，包括 virtio 设备状态（要保存 virtqueue 索引、特性位、配置空间，规模大）；
   - B：新 DM 不接管设备，只负责干净地回收：停掉 VM、释放 RAM、按原参数重新启动；
   - C：只补生命周期，由 HSM 在最后一个 fd 关闭时暂停或销毁没有主人的 VM。
3. ACRN 的做法是什么（acrn-dm 死掉后 VM 会怎样），以此为基准。

## 范围与时间盒

1 天。倾向 B 或 C；A 需要另立设计，不在本片。

## 调查结论与决定（2026-12-23）

调查报告：rk3588-gates/dmre/red/scope.md（D 上 arm64 实测 3 轮）。

**现状**
- `kill -9` DM 之后，VM2 照常运行，128 MB 大页一直钉着；同一 vmid 再启动会得到 `create: Invalid argument`。
- 没有欠着的请求时，用测试工具 `hsm_test` 可以停掉并销毁，RAM 能回来（2026-12-26 补：已不行，`hsm_test` 从没附着过的 fd 停 DM 的消费者回 `EPERM`，见 [HSM 随机测试](2026-12-26-hsm-ioctl-fuzz.md)）。
- 有欠着的请求时是死结：STOP 和 DESTROY 都回 EBUSY，要先起一个仅附着的 DM 接管。
- 更正「问题」一节：RAM 并非拿不回来，缺的是产品里的回收入口。
- ACRN 也没有接管：DM 死后 VM 若没暂停，销毁失败，页一直钉到 Service VM 重启。

**决定：做 B 的最小版，`hyper-dm --vmid N --reclaim`**
1. ~~走已有的仅附着路径 ATTACH。原 DM 还活着时得到 EBUSY，报错退出，什么都不动。~~ 这条在第 1 轮审查里被推翻（M1），见下。
2. 请求停止并进入 `dm_run`：欠着的请求按 unhandled 完成，然后 STOP 消费者。
3. 调 `launch_stop`：pause、destroy。只有 destroy 成功，HSM 才解除固定；失败时报错，不释放。
   - 实现时调整了顺序：pause 放在 `dm_run` 之前（回答欠着的请求时不再产生新的请求），STOP 之后等静默，`launch_stop` 只做 destroy。最终的步骤见「最终做法」。

**约束**
- 只能由用户显式执行，不自动回收：实时 VM 按设计可以在 DM 退出后继续运行。
- 只允许 DM 启动的 VM（post-launched）；静态 VM 和 Service VM 必须拒绝。
- `--reclaim` 不能和启动类选项（`--kernel`、设备、`--rtvm` 等）一起用。
- hypervisor、hsm.ko、uapi 都不变。DM 变，两份 initramfs 要重新 pin。

**放弃**：A（恢复 virtio 状态，等于热迁移）；C（DM 一死就销毁 VM，与已接受的接管设计冲突，还要改 hsm.ko）。

**设计模式**：不引入新结构，复用附着、`dm_run`、`launch_stop` 三段已有路径。

## 关卡② 第 1 轮：FAIL（strike 1）

- **M1**：决定第 1 条「原 DM 还活着时 ATTACH 得到 EBUSY」不成立。HSM 只在消费者运行时才回 EBUSY；实时 VM 的 DM 从不附着，普通 DM 在创建到附着之间也没有消费者。这时 `--reclaim` 会销毁 DM 还活着的 VM。
- **修正**：ATTACH 之前先用生命周期事件的登记判断 DM 是否还活着。DM 启动 VM 前都会登记，进程退出后登记随 fd 消失；登记被占用就拒绝。仍然只改 DM。
- 同时补：ABI minor 低于 12 时拒绝；quiesce 超时的 host 用例；实时 VM 的正反两个 gate 步骤。

### 第 1 轮之后的修正

- 旧 DM 在 D 上复现了 M1：销毁了 DM 还活着的实时 VM2（green/demo-olddm.log）。
- `--reclaim` 先登记生命周期事件，EBUSY 或其他任何错误都拒绝；工作期间一直占着登记，销毁前才放开。（2026-12-26 补：登记也随别人的 DESTROY 结束；`--reclaim` 自己销毁前已经放开，不受影响，见 [VM 被别的进程销毁之后](2026-12-26-vm-event-after-destroy.md)。）
- ABI minor 的检查不做：DM 看到的是 hypervisor 与 HSM 的较小值（1.10），按 1.12 拒绝等于永远拒绝。探测处留 `ponytail:` 注释。
- 仍开着的窗口：DM 在 VM_CREATE 之后、登记之前；此时只会销毁一个从未启动的 VM，那次启动随即失败。（2026-12-28 补：登记提前到 VM_CREATE 之后立刻做，窗口只剩两个相邻的 ioctl。`--reclaim` 的登记也改由 `launch_stop` 在销毁前放开，放开时发现 VM 已被换掉就不销毁，见 [DM 运行期间，VM 被别的进程改了状态](2026-12-28-dm-foreign-lifecycle.md)。）

## 最终做法（feat a1b0a857，test 03302caa）

`hyper-dm --vmid N --reclaim`，只能和 `--vmid` 一起用，实现在 `launch_reclaim`（devicemodel/core/launch.c）：

1. `VM_QUERY`：Service VM（bit 16）拒绝；空槽拒绝。
2. 静态 VM 用一次不会生效的 `SET_AFFINITY`（带 PMU、不带实时）探测：静态 VM 回 EPERM，拒绝；post-launched VM 回 EINVAL，继续；其余回答按错误拒绝。这个检查顺序由 `hypercall_test` 钉住。
3. 登记生命周期事件：EBUSY 表示 DM 还活着，拒绝；其他错误也拒绝；成功就一直占着，直到销毁之前才放开。
4. ATTACH，再查一次状态，还在运行就 pause，`dm_run` 回答欠着的请求再 STOP，`vm_wait_quiesced`。
5. `launch_stop`：`virtio_reset_all`、`vm_destroy`。destroy 成功后 HSM 解除固定。
6. 任何一步失败都报错，不释放；关掉 HSM fd 就放开了消费者，可以再跑一次。

## 关卡② 第 2 轮：PASS with nits

- 审查结论据协调者转述：PASS with nits，无 Major。
- **留下没改的 nit**：
  - 并发的另一个 `--reclaim` 占着登记时，也会打印 `its device model is still running`；
  - 静态 VM 的探测可以改用 pCPU 255、不带任何标志，这样就不依赖 PMU 标志；
  - 两个存活的变异体：fake HSM 不记录注销时传入的 fd 值；`vm_pause_quiesced` 的等待。
- 门禁结果、使用方法和已知缺口见[报告](../../reports/2026-12-24-dm-reclaim.md)。
- **已知缺口**（详见报告）：
  - DM 在 VM_CREATE 和事件登记之间看起来不是活着的，这时回收会销毁一个从未运行过的 VM；
  - 另一个 `--reclaim` 占着登记时，也会报 `its device model is still running`；
  - DM 自己关机时跑 `--reclaim`，可能抢先完成 destroy，RAM 不经清零回去（ADR-0038）；
  - `--launch-test` 不登记事件，不受保护；
  - 静态 VM 的探测依赖 hypervisor 的检查顺序；
  - ~~没有在 RK3588 上跑过~~（2026-12-24 补：已在 RK3588 上两次通过，见[报告](../../reports/2026-12-24-dm-reclaim.md)）；
  - `--tee` 和直通的回收各只用临时探针在 D 上跑过一次，没有固定的门禁步骤。
