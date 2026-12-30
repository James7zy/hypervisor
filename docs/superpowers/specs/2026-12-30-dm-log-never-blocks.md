# DM 的日志不能卡住 guest

- 日期：2026-12-30
- 基线：设计时 develop `5c56d7d0`；实现叠在两块磁盘那一片（`d3e61d09`）上，合入时是 develop `27a05188`
- 状态：已实现（产品 `4e02a5f1`，测试 `6fb94486`；分支上原为 `92634cf3`、`1f948440`，内容相同）；RED 阶段的偏离见第 9 节（main 裁定）
- 证据记号：H = 本机 host 实测；R = 读代码；I = 推断。原型：`dmlog/arch/{product,tests}.diff`；变异：`arch/mutants.txt`

## 1. 问题

DM 只有一个主循环，服务所有 io_req。它的 `printf` / `fprintf` 是阻塞写，没有时限。guest 能让它不停地打印；stdout 没人读时，循环停在 `write` 里。

现状实测（H：整个 DM 跑在测试扮演的 HSM 上，guest 反复协商 virtio-console 并给出未对齐的队列；共 21000 个请求）：

| stdout + stderr | 现状 | 原型 |
|---|---|---|
| 没人读的管道 | **第 3909 个请求后停住**，10 s 后被测试杀掉 | 全部服务，最长间隔 1 ms，rc=0 |
| 读端已关闭的管道 | **第 6 个请求时 DM 被 SIGPIPE 杀死** | 全部服务，rc=0 |
| 没人读的 socket（不带 tty 的 ssh、journald） | **第 1189 个后停住** | 同上 |
| 没人读的终端 | **第 1088 个后停住** | 同上 |
| 按了 Ctrl-S 的终端 | **第 6 个后停住** | 同上 |
| 满的磁盘（`/dev/full`） | 不卡：立即报错，行丢失 | 不卡，丢失的行有计数 |

停住之后（R）：

- 下一个访问 DM 设备的 vCPU 停在 BLOCKED_IO，直到有人读；不碰 DM 的 vCPU 照跑。
- guest 的 watchdog 在 hypervisor 里，照常到期并复位 VM，但复位后的重新加载要靠这个 DM，所以起不来。
- SIGTERM / SIGINT 只在 `ppoll` 里放行（`dm.c` `block_stop_signals`），所以停不下来，只能 `kill -9` 再 `--reclaim`。
- 被 SIGPIPE 杀死的 DM 与 `kill -9` 相同：VM 留在原处，没人服务。

门禁和板上脚本都把输出写进文件，所以从没碰到。

## 2. guest 运行时能触发的打印（R）

| 位置 | 触发 | 次数上限 |
|---|---|---|
| `core/virtio.c:74` | 每次协商特性 | 无 |
| `core/virtio.c:106` | 队列地址未对齐或不在 RAM | 无 |
| `core/virtio_vq.c:149`–`231`（11 处） | 坏的描述符链 | 每次复位一条 |
| `hw/virtio_rnd.c:93` | 同上，再加一行 | 每次复位一条 |
| `hw/ivshmem.c:129`、`:87` | 每次移动或开关 BAR2；映射失败 | 无 |
| `hw/xhci.c:225`、`:729` | 环或上下文地址错；TD 过长 | 无（前者每次控制器启动一条） |
| `core/pci_core.c:94`、`hw/virtio_pci.c:107` | BAR 重叠；门铃注册被拒 | 无 |
| `hw/virtio_net.c:293`、`hw/virtio_vsock.c:48` | vhost 启动失败 | 每次 DRIVER_OK 一条 |
| `hw/usb_pt.c:444`、`:451` | guest 复位端口而设备失败 | 无 |
| `core/launch.c:479`、`:522` 等 | guest 重启 | 无，每次约 2 行 |
| `core/dm.c:27` | 未处理的访问 | 共 16 条，已有上限 |
| `hw/ivshmem.c:58` | BAR2 被捕获 | 一条，已有上限 |

guest 的控制台输出**不走**这里：virtio-console 只在自己的缓冲里回环，满了就丢弃并计数。

## 3. 设计

新文件 `devicemodel/core/dm_log.c`，在一处处理，约 100 个打印点不改：

1. `dm_log_init()` 用 `fopencookie` 把 `stdout`、`stderr` 换成行缓冲流，写函数是 `log_write`。它代替 `main.c` 里的 `setvbuf`。
2. 等待时间由 `dm_log_wait(ms)` 决定（怎样等见第 10 节，评审后改过）：

   | 阶段 | 等多久 |
   |---|---|
   | VM 运行前 | 一直等，同今天，不丢 |
   | 主循环里 | 0：没有位置就丢，并计数 |
   | 主循环前后（启动、复位、结束） | 每段、每个流最多白等一次 1000 ms |

3. 管道和终端经 `/proc/self/fd/N` **重新打开**，在自己的打开文件上设 O_NONBLOCK。shell 和其他进程共用的那一个不变，测试会检查。
4. 忽略 SIGPIPE：读端没了只是丢行。
5. 下一次写得出去时，先写 `dm: N lines lost here, nobody took them`。两个流共用一个计数，因为结束时总有 stdout 的行，而 stderr 不一定再有。

（第 10 节取代本段）`poll` 和 O_NONBLOCK 缺一不可，两个变异各证明一半：只有 `poll`，终端剩的位置小于一行时仍会卡；只有 O_NONBLOCK，socket 不能重新打开，仍会卡。

**1000 ms 的依据**（I，算术）：管道腾出 4 KB 才算可写，读端若是 115200 波特的串口，要 0.36 s。没人读时，测试里含一次复位的整轮共 3.07 s（H），即三段各等一次；这段时间 VM 不是在复位就是在结束。唯一的例外是首次启动后的 “started” 一行，那时 vCPU 已在运行，最多等 1 s。

**门禁日志不变**：写进文件时每行照旧，只有真的丢了行才多出计数行。stderr 从无缓冲变为行缓冲，它的每条消息都以换行结束。

### 比较过的方案

| 方案 | 结论 |
|---|---|
| 只限速 | 不够：终端停住时第一行就卡 |
| 直接给 fd 1、2 设 O_NONBLOCK | 会改到 shell 和共用同一管道的进程；丢行也没有计数 |
| 有界缓冲加写线程 | 也能覆盖慢磁盘；但要锁、条件变量、结束时限时刷出，DM 崩溃时最后几行会丢；代码更多 |
| syslog | Service VM 没有 syslogd；`/dev/log` 满了同样会阻塞；门禁脚本读不到 |
| `RWF_NOWAIT` | 终端不支持 |

不引入 GoF 模式；`fopencookie` 是 libc 已有的钩子。

## 4. 与 dmmulti A 部分的关系

相互独立。重叠的文件只有 `main.c` 和 `dm.h`，改的是不同的段。dmmulti 的 disks、red-tests、nics 三个补丁依次打在本原型之上，全部干净（H）；合并后的结果当时没有编译；实现直接叠在它上面，编译和测试见第 10 节。`virtio_block.c`、`virtio_pci.*` 和 red-tests 里的测试都不碰。

QEMU 场景放在 `run_linux_xvm_test.py`，dmmulti 不改它。

## 5. 测试

- **T1** `tests/host/dm_log_test.c`（新）：整个 DM，测试扮演 HSM 和 guest，21000 个请求引起 6000 行。stdout 依次是文件、`poll` 从不说有位置的设备、读得晚的管道、满的磁盘、没人读的管道、读端已关的管道、socket、终端、按了 Ctrl-S 的终端、关闭的 fd；另有 `--reclaim`、VM 启动前的一次 SIGTERM、总被别的写者抢先、一次只收一个字节。每个请求都不等读端，每行要么在，要么有计数。30 个断言，约 25 s。
- **T2** `run_linux_xvm_test.py`：已有的 “SIGKILL 后 reclaim” 场景改用一个没人读的 FIFO，只留两页空位；VM2 重新绑定 virtio-console 200 次，之后原有检查照做，最后核对管道确实是满的。数据见第 9 节。
- x86 共用同一份代码：静态的 arm64 和 x86 `hyper-dm` 都能编译，经管道能输出启动错误（H，arm64 用 qemu-aarch64）。`test-x86-dm` 必跑，不加场景。

变异共 47 个（H，`green/mutants.txt`，另有一个不改的对照）：44 个被杀（其中“`--reclaim` 循环后不等”在 `58ed98e8` 上还活着，因为时间下界写成了 2 s；`1f948440` 改为 3 s 后被杀），活下来的三个与原代码等价（R）：“EINTR 后再等一次”（信号已经把时限改成 0，再等也立即返回）、“EINTR 当成可写”（`poll` 被信号打断后去写，信号已经把时限改成 0）和“睡眠被信号打断也接着试”（下一轮同样看到时限 0）。

T1 的 `lost == 0 && … n->wrote == all`、`SERVED(null) && n->wrote == all …`、`n->refused > 0 && …` 三条（`1f948440` 的 334、337、357 行）在基线上也失败，但不是因为缺陷：基线由 libc 自己写，不经过测试包住的 `write`，计数总是 0。

整套 `make host-test` 在两个提交上各自 rc=0（H，`green/percommit/`）；全部变异在 `58ed98e8` 上跑完，`--reclaim` 和 EINTR 的几个在 `1f948440` 上重跑。

## 6. 预算

- 产品：`dm_log.c` 去掉注释和空行为 87 行，接线约 10 行。**超过 60 行的目标约 40 行**（已接受）。可以退让的：丢行计数（约 7 行）；“只等一次”（约 5 行）。不建议：前者让丢行无声无息，后者会让没人读时的结束拖到 9 s 以上。
- 测试：T1 去掉注释和空行为 361 行，**超过 80 行的目标**（批准时 196 行）。
- 时间盒：半天。提交：产品一个，测试一个，文档一个。

## 7. 门禁

1. `make host-test`，三项静态检查，arm64 和 x86 的 DM 编译 0 警告。
2. D：`make test-linux` 三次；`test-hsm-fuzz`；`test-x86-dm` svm、vmx 各一次。
3. 两个 initramfs 要重建并换钉，因为 DM 变了。与 dmmulti 同批合入时只换一次。
4. RK3588：两台静态 VM 到 shell，起停一次 VM2。

停止条件：T2 在基线上不超时，说明场景没有打满管道，先修场景，不要放宽。

## 8. 已知缺口

- G1 **guest 仍能写满磁盘或 tmpfs**：日志写进文件时没有总量上限；写进 tmpfs 会吃掉 Service VM 的内存。本片只保证不卡。触发条件：DM 日志长期写文件时，给每类消息加上限（同 `DM_MISS_LOG_MAX`）。
- G2 普通文件的写不受 `poll` 约束：磁盘很慢或 NFS 断开时仍会卡。需要时再换成写线程。
- G3 已关闭：测试扮演 HSM，在 VM_START 里把管道写满（第 9 节）。
- G4 USB keeper 是另一个进程，直接写 fd 2，仍会阻塞；它不服务 guest，但归还设备可能因此推迟。
- G5 `/proc` 没挂载，或者没有权限重新打开那个终端（例如 `su` 之后）时，退回到只有 `poll`：终端快满时仍会卡住 DM。

## 9. RED 阶段的偏离（2026-12-30，main 裁定）

实现必须比原型多做三件事；参考改法在 `dmlog/red/ref-fix.diff`，T1 对原型恰好因此失败：

- **D1 关闭的 fd 0–2**：`dm_log_init` 在打开任何文件之前，把已关闭的 0、1、2 都接到 `/dev/null`。否则 `hyper-dm … >&-` 时 HSM 得到 1 号，它从不报 POLLOUT，原型在 VM 启动前永远等待（基线不会）；三个都关闭时，磁盘镜像得到 2 号，日志写进 guest 的磁盘（基线与原型都有，H）。
- **D2 EAGAIN**：`poll` 说有位置，另一个写者先占了，`write` 返回 EAGAIN。允许等待的阶段里睡约 1 ms 再试。限制：只对 EAGAIN 重试，EINTR 不重试（否则 VM 启动前的 SIGTERM 失效）；每次写一行一个截止时间，到期置 `stuck`；主循环的 0 ms 阶段从不重试，丢弃并计数。原型在 VM 运行前就丢行：两个线程写一个读得慢的终端，6000 行丢约 700 行，基线不丢（H）。
- **D3 `--reclaim`**：attach 之前 `dm_log_wait(DM_LOG_END_MS)`，`dm_run` 之前 0，之后再 `DM_LOG_END_MS`，因为 VM 的 vCPU 已在运行；原来没人读时会永远卡住。

测试的变化：

- T2 原写法用 virtio-rng，它协商时不打印，基线照样通过（D 上实测）；改用 virtio-console，并在最后核对管道是满的。D 上 200 次用 5.5–6.6 s（7 次），时限取 60 s；基线三次都在这一步超时，vCPU 2.1 停在 BLOCKED_IO。
- T1 把 `poll`、`write` 包起来计数，判定不依赖本机的管道大小和负载；多了 D1–D3、启动行、VM 启动前的 SIGTERM 和两个线程同时打印。整个约 25 s。

## 10. 实现（2026-12-30，含第一轮评审后的修改）

- **先写，后等**：不会阻塞的 fd（自己重新打开的，或给来时已带 O_NONBLOCK 的）直接写；EAGAIN 后睡 1 ms 再写，直到时限，不靠 `poll`。只有会阻塞的 fd（socket、重新打开失败的）在 VM 运行后先问 `poll`；VM 运行前直接阻塞写，同基线。原因是 `poll` 不可信：
  - `/dev/kmsg` 从不报 POLLOUT，`hyper-dm … > /dev/kmsg` 会在创建 VM 之前永远等待；
  - 串口和 hvc 终端在待发超过 256 字节时就不报 POLLOUT，而缓冲有 4096 字节，一阵消息会白白丢行。
- 整行一个截止时间，到期才置 `stuck`；`dm_log_wait` 只在时限改变时清它，所以复位前后算一段，没人读时整轮从 4.1 s 降到 3.1 s（H）。
- **停止信号**：`on_signal` 调 `dm_log_wait(0)`，VM 启动前一次 SIGTERM 就够；基线上它只打断一行，下一行又永远等。
- **`stty tostop`**：忽略 SIGTTOU，后台的 DM 不会在第一行被停住（H，`green/tostop.py`：基线停在信号 22）。代价：用户设了 tostop 也会看到 DM 的输出。
- **原设计漏掉的一处**：`usb_pt.c` 的 `connect_all` 用 `dprintf(2, …)`，guest 复位端口失败时会在主循环里走到它。现在 DM 自己走 stderr 流，只有 keeper 进程仍直接写 2 号（G4）。
- 仍直接写 2 号的还有 libc 的 abort 信息和 sanitizer：管道满时会停在那里而不退出（R，与基线相同）。
- G6 重新打开失败（没有 `/proc`，或没有权限）的 `/dev/kmsg`、串口仍靠 `poll`：VM 运行后丢行。
- G7 stdout 若是伪终端的主端，重新打开会得到另一个伪终端，行会丢（I）。
- G9 fd 保持阻塞写时（例如 socket），在 VM 运行之前，SIGTERM 若恰好落在 `write` 之前会被错过，要再发一次。
- G8 给来的 fd 是否带 O_NONBLOCK 只在启动时看一次（`dm_log_init`）：别的进程之后在共用的 socket 上清掉它，写又会阻塞。
- **对用户的变化**：`hyper-dm … | head`、`| grep -m1 …` 的读端结束后，DM 不再被 SIGPIPE 杀死，继续服务 VM，要用 SIGTERM 结束。shell 会等整条管道，前台命令因此不返回；只想看启动行时，把日志写进文件再 grep。

## 11. RK3588 与审查（2026-12-30）

- 审查：第一轮不通过（stdout 为 `/dev/kmsg` 时在创建 VM 之前卡住；串口还有空间时丢行，都因为先 `poll` 再写），改为先写之后复查 PASS。架构师关卡②有条件通过。
- RK3588（`green/board-run/run1.out`，一次上电，第一次就全部通过）：
  - 没人读的管道写满 65476 字节，console 仍在 7.7 s 内绑定 200 次，之后两块盘读写、VM2 重启都正常；SIGTERM 后 1.1 s 以 rc 0 结束。
  - 读的一方在启动后就退出，DM 继续服务，结果相同，SIGTERM 后 0.1 s 结束。
  - 日志写进文件：201 行一行不少，磁盘错误 0，表页归还。
- 完整门禁：`6fb94486` 上 15 个任务一次通过，含 30 分钟长跑；所有日志里没有出现“lines lost here”。
