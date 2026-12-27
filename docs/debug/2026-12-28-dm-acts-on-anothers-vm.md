# 旧 DM 启动或销毁了别人的 VM

日期：2026-12-28　规格：[DM 运行期间，VM 被别的进程改了状态](../superpowers/specs/2026-12-28-dm-foreign-lifecycle.md)

环境：QEMU arm64，Service VM 里的真实 DM，"别的进程"是 `hsm_test vmop`。下面的 lc：0 EMPTY，1 CREATED，2 STARTED。

## 1. 旧 DM 动了不属于它的 VM（8fe02b41）

**现象**：DM 正在装载 VM2 的内核，别的进程销毁 VM2 并用同一个 vmid 新建一个。
- 装载成功：旧 DM 打印 `started`，把刚创建、还没有 RAM 的新 VM 启动了（lc 1 → 2）。客体第一条取指就是 Stage-2 fault，旧 DM 一直占着这个 vmid。
- 装载失败：旧 DM 打印 `vm2 destroyed`，销毁的是新 VM（lc 1 → 0）。

**原因**：[前一片](../superpowers/specs/2026-12-26-vm-event-after-destroy.md)让 DESTROY 结束注册并通知持有者一次，DM 被唤醒时据此判断 VM 还是不是自己的。但只有运行期的唤醒会问：
- 装载之后、START 之前，DM 读空 eventfd，为的是只算这次启动的事件。DESTROY 的那次通知也被读掉了，之后没有别的地方会问。
- 收尾时，注销注册的返回值已经是 EINVAL（"VM 没了"），却被丢弃，接着无条件 DESTROY。
- 注册要等 `launch_create` 做完才有，在那之前丢了 VM 没有任何通知。

窗口是整个装载时间，不是微秒级；客体自己 reset 之后重新装载时也有。

```mermaid
sequenceDiagram
    participant A as 旧 DM
    participant H as hsm.ko
    participant X as 别的进程
    participant N as 新 VM2
    A->>H: CREATE，注册 eventfd
    Note over A: 装载内核
    X->>H: DESTROY vm2
    H-->>A: 结束注册，通知一次
    X->>H: CREATE vm2
    H-->>N: lc 1
    A->>A: 读空 eventfd，通知丢失
    rect rgb(255, 235, 235)
    Note over A,N: 修复前
    A->>H: START vm2（装载失败则是 DESTROY）
    H-->>N: 没有 RAM 就被启动，或被销毁
    end
    rect rgb(235, 255, 235)
    Note over A,N: 修复后
    A->>H: 注销注册
    H-->>A: EINVAL：VM 已不是你的
    Note over A: 不碰 vmid，放掉自己的设备和 RAM，ESTALE
    end
```

**怎么稳定复现**：
- 装载失败：内核给一个 FIFO，DM 停在 `open()`，换掉 VM2 之后测试再打开 FIFO 放它继续（不写，写可能撞上 DM 关闭而收到 SIGPIPE），不靠时间。
- 装载成功：DM 打印出 `real-time` 后立刻 SIGSTOP，换掉 VM2，再 SIGCONT。

**修复**：创建后立刻注册；读空 eventfd 之后问一次；`launch_stop` 成为唯一调用 `vm_destroy` 的地方，暂停前问一次，销毁前的注销再答一次。

## 2. 实时 VM 被别人 RESET，SIGTERM 后留下（4079aa30）

DM 收到 SIGTERM 时只看"是实时 VM"，就打印 `left running` 以 0 退出；VM2 其实是 lc 1，32768 页仍被 pin。现在先问归属、再查状态，仍是 STARTED 才留下。

归属必须先问。只用"新 VM 刚 CREATE"的用例抓不到顺序写反，因为写反的 DM 不会留下 CREATED 的 VM，会走到 `launch_stop` 再问一次；要用"新 VM 已在运行"的用例才抓得到。

## 3. 收尾按"我启动过没有"决定是否暂停（4079aa30）

- 装载期间被别人启动：DM 认为没启动过，不暂停，DESTROY 得 EBUSY，留下运行中的 VM2 和 32768 页。
- START 因此被拒时，客体可能已欠着一个 I/O 请求：只撤消费者会失败，DESTROY 也被拒。
- 客体重启前恰好被别人暂停：PAUSE 得 EBUSY，VM2 被销毁而不是重启。
- 运行中被别人暂停：再次 PAUSE 得 EBUSY，跳过等静默，误报失败，rc=1。

现在按 `VM_QUERY` 的状态决定，`--reclaim` 共用同一段；START 被拒时先应答请求、撤掉消费者再销毁。START 被拒和重启这两条来自评审，只有 host 测试。

## 4. 板上 fuzz 之后的 8 页（很可能不是泄漏）

[hsm.ko 随机测试](../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)上板时，fuzz 结束后立刻读到还 pin 着 8 页，按代码找不到持有者。

pin 页数是 `/proc/vmstat` 里 `nr_foll_pin_acquired` 减 `nr_foll_pin_released`。两个计数按 CPU 记，约 1 s 才汇总一次。在 QEMU 上跑 6 轮 3 s 的 fuzz，每轮结束立刻读，然后读 `/proc/sys/vm/stat_refresh`（强制汇总）再读一次：

| 轮 | 1 | 2 | 3 | 4 | 5 | 6 |
|---|---|---|---|---|---|---|
| 立刻读 | -1 | 6 | -11 | 17 | 5 | -14 |
| 汇总后 | 0 | 0 | 0 | 0 | 0 | 0 |

负数不可能是泄漏，8 在这个偏差范围内。**板上没有验证**，所以只能说很可能。门禁的 `foll_pins()` 现在先读 `stat_refresh`。

## 教训

- 清空一个通知之前，先想清楚里面可能有哪几种事件；清掉之后要重新查一次状态。
- 返回值已经说了"不是你的"，就不能写成 `(void)`。
- 收尾要看对象现在的状态，不看自己做过什么：别的进程也能改它。
- 读 `/proc/vmstat` 做精确比较之前，先读 `/proc/sys/vm/stat_refresh`。
