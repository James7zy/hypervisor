# DM：Service VM 的随机数没有种子时，virtio-rnd 不能卡住主循环

- 状态：**已批准，已实现**（产品 `6f31a9fb`，测试 `aa2e6db3`）；审查、门禁、RK3588 均通过。日期 2026-12-30
- 基线：develop `185c06fb`；与 dmvm3 叠在一起过门禁，要在 dmmulti 之前合入
- 风险：R2（DM 启动路径，arm64 与 x86 共用）
- 证据：`hv-artifacts/rk3588-gates/rndblock/` 下的 `arch/`（设计时的实验）、`red/`（QEMU 对照、`x86-svm.log`）、`green/`（逐提交构建、变异）；真机证明在 `rk3588-gates/dmvm3/green/diag-run/run1.out`

证据等级：**H** = host 上跑过；**L** = 已有的门禁或真机日志；**R** = 读源码；**I** = 推断。

## 1. 原因

DM 只有一个主循环。virtio-rnd 在里面用 `readv` 读 `/dev/urandom`，注释说它不会阻塞。Service VM 的内核随机数发生器（CRNG）还没有种子时，这句话是错的（R，Linux 6.12.103 `drivers/char/random.c`）：

1. `urandom_read_iter` 先调 `try_to_generate_entropy()`，靠定时器抖动攒够 256 bit 才返回，要几秒；
2. 如果平台攒不出来，它照样返回，给的是**弱随机数**，只在 Service VM 的内核日志里留一行，guest 和 DM 都不知道。

所以这里有两个缺陷：卡住主循环；可能不声不响地把弱随机数交给 guest。

**时间对得上。** 每个 tick 攒一次，HZ = 250，所以最少要 256 × 4 ms = 1024 ms，再乘以“几次采样算 1 bit”。

| 平台 | 停顿 | 折合每 bit 采样数 |
|---|---|---|
| QEMU，DM 里给 `readv` 计时，三次 | 1031、1064、1089 ms（L，`diag-run/qemu-*.log`） | 1 |
| RK3588 | `readv` 8763 ms（L，`diag-run/run1.out`）；更早一次只量到 VM2 停 8420 ms | 8。计数器 24 MHz，一格 41.7 ns，紧循环约 8 次读到同一个值（I） |

**每次都发生在同一处。** dmvm3 的 12 份 QEMU 日志中，`random: crng init done` 都出现在 VM2 执行 `insmod virtio-rng` 的那一步，没有一次更早（L）。

**真机已证实（L，RK3588，`diag-run/run1.out`；预期事先写在同目录的 `prediction.txt`）。** hypervisor 是 dmvm3 的，只在 DM 里给 `readv` 计时：

| Service VM 的种子 | DM 的 `readv`（64 字节） | VM2 的 `insmod virtio-rng` | VM2 的 CPU1 最长停顿 |
|---|---|---|---|
| 没有 | 8763 ms | 8770 ms | 8820 ms，其间 hypervisor 的转储显示 vCPU 2.1 是 BLOCKED_IO |
| 已有 | 11 µs | 0 ms | 没有停顿 |

有种子之后，VM2 和 VM3 同时做 180 s I/O，没有 500 ms 以上的停顿。没有在板上测 develop 本身；QEMU 上 develop 有同样的缺陷。

**x86 分两种情况（L）。** 设计时写的“x86 的 Service VM 开机 0.1 s 就有种子”只对 VMX 成立。SVM 门禁跑在 TCG 上，没有 RDRAND：开机 107 s、拉起第一个带 `--vrnd` 的 VM2 之前，`entropy_avail` 还是 177（`red/x86-svm.log`）。所以 SVM 上同样有这个缺陷，修好后 DM 会打印等待那一行；从那次查询到 VM2 拉起共 2.94 s，等待不超过约 3 s。

## 2. 方案

**结论：DM 在 guest 启动之前等一次种子，主循环不改。** 产品新增 33 行，其中约一半是注释。

新函数 `virtio_rnd_open()` 代替 `main.c` 里的 `open("/dev/urandom")`：

1. `getrandom(GRND_NONBLOCK)` 问一次。有种子就直接打开，不等。
2. 没有种子：打印 `virtio_rnd: waiting for the kernel's random number generator`，再用阻塞的 `getrandom` 等。这次调用本身会触发内核攒种子。
3. 等到之后打开 `/dev/urandom`。CRNG 有了种子就不会再失去（R：`crng_init` 只升不降），所以主循环里的 `readv` 从此不再等，也不会给弱随机数。

```mermaid
sequenceDiagram
    participant D as DM main.c
    participant K as Service VM 内核
    participant G as guest
    D->>K: getrandom(NONBLOCK)
    K-->>D: EAGAIN（没有种子）
    D->>D: 打印一行
    D->>K: getrandom(阻塞)
    Note over K: 攒种子：板上约 8.8 s，QEMU arm64 约 1.1 s
    K-->>D: 返回
    D->>K: 打开 /dev/urandom，创建并启动 VM
    G->>D: 要随机数
    D->>K: readv，不等
    D-->>G: 应答
```

要小心的几件事因此都不存在：

| 情况 | 结果 |
|---|---|
| guest 复位 | 等待早已结束，没有挂着的请求 |
| 等待期间 guest 再次通知 | guest 还没有启动 |
| 等待期间停 DM | `SIGTERM` 或 `SIGINT` 让 `getrandom` 回 EINTR，DM 打印 `rng: Interrupted system call` 后退出，rc 1，与“载入内核时被停”相同。此时 VM 还没有创建，没有东西要收回。退出途中再来信号没有影响。virtio-blk 的 worker 屏蔽这两个信号，所以信号总是打断主线程的等待 |
| `getrandom` 失败（如 ENOSYS） | 报错退出，rc 1，不拿可能弱的随机数去拉起 VM |
| `--reclaim`、不带 `--vrnd` | 走不到这里，行为不变 |
| 种子一直攒不出来 | DM 停在启动处，日志里有那一行；以前是悄悄给弱随机数 |

**代价**：每次 Service VM 开机后，第一个带 `--vrnd` 的 VM 晚启动，晚的正好是还没攒够的时间：板上最多约 8.8 s，QEMU arm64 约 1.1 s，x86 SVM（TCG）不超过约 3 s，VMX 为 0。以后的 VM 和重启不等。不带 `--vrnd` 的 VM 不等。实时 VM 本来就不能带它。

等待放在 tap 创建之后（设备的原有次序），所以等 `tap0` 出现的脚本不受影响。

### 比较过的做法

| 做法 | 产品行数（约） | 为什么不选 |
|---|---|---|
| **启动时等一次** | 33 | 选它 |
| 主循环里用非阻塞读，未就绪时把请求留在环上，`/dev/random` 可读时再服务 | 40 | guest 能立刻启动，但要多一个事件源（21 个已满，又与 dmmulti 冲突）和一个等待状态。非阻塞读和 poll 都**不会触发**内核攒种子，只靠中断要等很久，所以还得另起一个线程去触发 |
| 非阻塞读，未就绪时回 0 字节 | 5 | Linux 的 virtio-rng 收到长度 0 后不再发请求，下一次读永远等下去（R，`virtio_read`、`copy_data`）：VM2 的 hwrng 就此报废 |
| 像 virtio-blk 那样加 worker | 80 | 只为一生一次的等待，常驻一个线程、一套锁和代际 |
| 用硬件给 Service VM 种子（SMCCC TRNG 或设备树 `rng-seed`） | 要改 hypervisor | 根本办法，能把等待降到 0，但每个平台都要做，而且没有硬件源的平台仍需要本方案 |

第二种做法的重新考虑条件：有人不能接受第一个 VM 晚启动。那时先试更便宜的：Service VM 的 init 在后台读一次 `/dev/random`，一行就能把等待移到开机阶段。本片不做，因为它会让 `crng init done` 这行在随机位置插进门禁的控制台输出。

不引入设计模式。

## 3. DM 其他后端里的同类问题

逐个查了主循环能走到的系统调用。**本片只修 virtio-rnd，其余记为已知缺口。**

| 位置 | 能卡多久 | guest 能触发吗 | 证据 |
|---|---|---|---|
| `usb_pt.c` `pt_reset` | 平时 0.1–0.15 s；设备不应答时约 1 分钟。之前的 `pt_drain` 每次 poll 最多再等 1 s | 能，复位端口 | 文件头已写明的限制 |
| `usb_pt.c` SET_INTERFACE、CLEAR_HALT | 最多 5 s | 能 | 同上 |
| `usb_pt.c` `pt_back`（设备重新插上） | 等 usbcore 的设备锁，加 GET_CONFIGURATION 最多 1 s | 不能，要有人插拔 | R，`pt_uevents` 的注释 |
| `virtio_gpio.c` 读、写、配置 ioctl | SoC 自带的 GPIO 是微秒级；挂在 I2C 上的扩展芯片要等总线，可到秒级 | 能 | R：内核用 `*_cansleep` 接口；没有实测 |
| 所有 `printf`、`fprintf` | stdout 是没人读的管道或终端时，**一直卡住**；写普通文件时要看磁盘 | 能：每次协商特性、每条坏链、每次移动 ivshmem 的 BAR2 都打印一行，没有次数上限 | R：`virtio.c`、`virtio_vq.c`、`ivshmem.c` |
| vhost-net 的启动、停止 | 等 vhost 线程做完手上的活，通常几毫秒以内 | 能，复位网卡 | R：`vhost_dev_flush`；没有实测。零拷贝默认关闭，不等包发完 |

查过、不会长时间卡住的：

- virtio-console：只在内存里回环，不写 pty。
- virtio-net 的 tap：非阻塞。virtio-vsock：数据全在内核的 vhost 里。
- virtio-blk 的读写和 `fdatasync`、virtio-i2c：在 worker 里，主循环最多等一次内存拷贝。
- virtio-input、USB tablet：evdev 非阻塞读，写 LED 只入队。
- `vm_destroy_ioreq_client`（最多约 1 s）、`vm_wait_quiesced`（最多 2 s）、重启时重新读内核文件：都在 VM 停下之后。

其中最值得下一个处理的是 `printf`：guest 能触发，而且没有时间上限。当前的门禁和板上脚本都把输出写进 tmpfs 里的文件，所以碰不到。

## 4. 测试

### 4.1 host：`dm_rng_seed_test`

把整个 DM（含 `main.c`）编到 host 上，用 `--wrap=getrandom,--wrap=open,--wrap=ioctl` 模拟发生器和 HSM，检查调用次序。原设计只测 `virtio_rnd_open()` 本身，看不到它与创建 VM 的先后，所以换成这个。

| 情况 | 期望 |
|---|---|
| 没有种子 | 问、打印一行、等、打开（带 `CLOEXEC`）、创建 VM |
| 不带 `--vrnd` | 直接创建 VM |
| 等待时收到 `SIGTERM` | 问、打印、等；没有打开，没有创建，rc 1 |
| `getrandom` 一直失败 | 没有打开，没有创建，rc 1 |
| 已有种子 | 问、打开、创建；不等，不打印 |

RED（H）：今天的 DM 在五条里失败四条（“不带 `--vrnd`”本来就对）。变异：15 个，结果见第 8 节。测试 128 行，另加 Makefile 的规则。

### 4.2 QEMU：没有种子的 Service VM

加在 dmvm3 的双 DM 门禁（`run_linux_two_dm_test.py`）里第一次拉起 VM2 的前后，随 dmvm3 的 test 提交进入（`red/two-dm-seed.patch`）：

1. 拉起之前，`/proc/sys/kernel/random/entropy_avail` 小于 256，即没有种子。等于 256 时报错，不让这一步空过。
2. VM2 到 shell 时，该值等于 256。
3. 等待那一行在 VM2 的 DM 日志里有一行，在 VM3 的里没有。

结果（L）：今天的 DM 三次都在第 2 条失败，原型三次都通过。另一个试验脚本（`red/again.py`，不入库）确认，重新绑定驱动、VM2 重启、第二个 DM、再次拉起 VM2 都不会再等。

不加新的时间门限。现有的“心跳间隔小于 1 s”（`ran()`）保持不变。

**x86 不断言等待那一行，有或没有都不断言**：SVM 上会有，VMX 上没有，取决于 CPU 有没有 RDRAND，与 DM 对不对无关。已有的 `--vrnd` 步骤（`make test-x86-linux`）照常通过即可；SVM 上用原型跑过一次，rc 0（L）。

## 5. 门禁与交付

1. `make host-test`、三项静态检查、`make dm`、`make dm-x86`，0 警告。
2. D：双 DM 门禁（RED 已跑：今天的 DM 三次失败，原型三次通过；产品提交与原型逐字相同，不再单独跑），与 dmvm3 叠起来后再跑；`make test-linux`、`make test-soak`、`make test-x86-linux`、`make test-x86-dm`（svm 和 `X86=vmx`）各一次。hypervisor 没有改动。
3. RK3588：dmvm3 的板上场景。**通过条件**：DM 日志里有等待那一行；VM2 的 A2 步骤最长心跳间隔小于 1 s，这是该场景事先写下的预期，修好前的 8420 ms 和 8820 ms 正是违反了它。同时记录 VM2 晚启动了多久。
4. 镜像：`hyper-dm` 变了，arm64 和 x86 的 initramfs 都要换。**与 dmvm3 一起重建一次、一次换完**，更新两处 sha256。
5. 提交：一个产品提交、一个 test 提交、一个 doc 提交。`current-architecture.md` 改 virtio-rnd 的两处；dm019 的旧 spec 有两处写着“urandom 不阻塞”，各加一句更正。

**时间盒**：半天，含上板。到期未完成的记为缺口。

## 6. 停止条件

- 实验推翻了原因（先读过 `/dev/random` 之后 VM2 仍停顿 8 s）：停。弱随机数那个缺陷仍在，但优先级由架构师重定。
- 需要改主循环、`hsm.ko` 或 hypervisor：停。
- 原有场景的断言不改就过不了：停下找原因。

## 7. 已知缺口

- G1 第 3 节表里的六类阻塞都还在，都能让主循环停下，guest 等着 DM 的那个 CPU 跟着停。后续按这个次序处理：
  1. `printf` / `fprintf`：stdout 是没人读的管道或终端时一直卡住，guest 能触发，没有上限；
  2. USB 直通的端口复位（最坏约 1 分钟）和 SET_INTERFACE、CLEAR_HALT（最多 5 s），guest 能触发；
  3. 挂在 I2C 上的 GPIO 扩展芯片，可到秒级，guest 能触发，没有实测；
  4. USB 设备重新插上（最多约 1 s）和 vhost-net 的启停（通常几毫秒），没有实测。
- G2 信号恰好落在“检查之后、`getrandom` 开始之前”时，要等种子攒完才退出（rc 1，不启动 VM），板上最多约 8.8 s。等待中再发一次信号就能立刻结束等待。
- G3 等待没有超时。极端平台上可能要几分钟，日志会说明在等什么。
- G4 Service VM 自己的其他程序在没有种子时也会等，与 DM 无关。
- G5 等待被信号打断、有真实内核参与的情形没有实测：host 测试里的 EINTR 是模拟的，内核一侧是读源码（`wait_for_random_bytes` 用可中断的等待，攒种子的循环检查 `signal_pending`）。
- G6 `dm_rng_seed_test` 的父进程读管道、等子进程都没有超时：DM 若因回归而不退出，`make host-test` 会挂住，而不是报失败（审查的小问题，不为它重做）。

## 8. 实现与自测结果（2026-12-30）

- 产品 `6f31a9fb`：新增 33 行，删除 6 行，与 RED 的原型相同。逐一核对过 `main.c` 的出错路径，没有需要改的地方。
- 逐提交构建与 `make host-test`：两个提交各自 `make dm`、`make dm-x86` 0 警告，`make host-test` rc 0（H，`green/percommit.txt`）。
- 变异：RED 的 15 个全部被抓到，未改的产品通过（H，`green/host-mutants.txt`）。另把测试里的 `SIGTERM` 换成连续两次 `SIGINT`，也通过；这一项没有入库。
- 审查：独立审查 PASS，无严重或重要问题；两个次要问题记为 G2、G6。架构师关卡②有条件通过，条件是下面的门禁与真机
- 门禁：叠合后的 `89f3470c`，58 个 QEMU 任务全部一次通过（`stack23/gate/sum`）：`make test`、30 分钟长跑、`test-linux` 三遍（含两个 DM 的场景）、hsm-fuzz 两个种子、OP-TEE `dm_tee` 与 `dm_tee_full`、ARM 场景 13 个各三遍、`test-x86-dm` 与 `test-x86-linux`（svm、vmx、关掉 posted interrupts 的 vmx）；RK3588 通用验收通过
- RK3588（与 dmvm3 同一次启动，`dmvm3/green/board-run2/run1.out`）：启动 VM2 前 `entropy_avail` 为 5，之后 256；VM2 的 DM 打印一行等待，VM3 的 DM 不打印；VM2 发起后 14.2 s 到 shell（等待含在内）；加载驱动加读 4 KB 随机数 0.03 s；心跳最长间隔 110 ms（修复前 8820 ms）
