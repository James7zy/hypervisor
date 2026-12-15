# USB 直通：DM 被 SIGKILL 或崩溃时也把设备交还 Service VM

> 日期：2026-12-14。Jira HV-66（重开）。[换口报告](../../reports/2026-12-14-usb-pt-follow.md) 与[归还报告](../../reports/2026-12-14-usb-pt-rebind.md) 的剩余缺口：“SIGKILL 或崩溃时不交还接口”。时间盒约 3 小时。

## 背景

- 正常退出时，`atexit(usb_pt_release_all)` 对每个拿走的接口先 `RELEASEINTERFACE`，再 `USBDEVFS_CONNECT`，让 Service VM 的驱动重新绑定。
- DM 被 SIGKILL（OOM killer、`kill -9`）或崩溃时，atexit 不执行。内核关闭 usbfs 文件时 `usbdev_release` → `releaseintf` 只释放接口，并且压掉 uevent，不会重新探测驱动。
- 结果：借出的设备在 Service VM 里一直没有驱动。借出的是 Service VM 的键盘时，Service VM 就没有键盘了。

## 设计

- **守护进程（keeper）**：第一次成功借出时，DM fork 一个小进程。
    - 它一 fork 就关掉除通信 socket 以外的所有 fd，特别是 HSM/VM 的 fd，免得 DM 死后 VM 因为 fd 还开着而销毁不了。
    - 它和 DM 之间是一个 `socketpair(AF_UNIX, SOCK_SEQPACKET)`。
- **登记**：DM 每次拿到接口（首次借出、插回后借回）就把 usbfs fd 和拿走的接口号用 `SCM_RIGHTS` 发给 keeper。usbfs 的认领属于打开的文件（`usb_dev_state`），keeper 收到的 fd 指向同一个文件，所以它可以替 DM 交还。
    - 设备被拔出、DM 关掉它的 fd 时，也通知 keeper 丢掉对应的 fd；否则 keeper 一直占着已拔出设备的文件。
- **交还**：keeper 在 socket 上读到 EOF（DM 不管因为什么死掉）时，对手里每个设备做和 `pt_give_back` 一样的事（先全部 `RELEASEINTERFACE`，再逐个 `CONNECT`），然后退出。
- **正常退出**：DM 自己交还后，先告诉 keeper“已交还”，keeper 不再动作直接退出。DM 交还某个设备（例如借出中途失败）时同样通知 keeper 丢掉它。
- **keeper 起不来**（fork 或 socketpair 失败）：打印一行到 stderr，照常借出，只是退回到今天的行为。

## 不做

- DM 被 SIGKILL 后 VM2 那一侧的清理（HSM 关 fd 时已有的行为不变）。
- keeper 自己被杀：它和 DM 同时被杀时退回到今天的行为。

## 验收

1. **host 测试**：
    - 借出后杀掉 DM 一侧（关掉 socket，或在 fork 出的子进程里借出后 `_exit`/`SIGKILL`）：keeper 对拿走的每个接口先 release 再 connect；
    - 正常退出：只交还一次（DM 交还，keeper 不重复）；
    - 拔出后的设备：keeper 不再拿它的旧 fd；插回后用新 fd；
    - keeper 没有继承 socket 以外的 fd；
    - fork 失败时照常借出。
2. **Linux gate**：借出 Service VM 的键盘（已有步骤），`kill -9` DM：Service VM 里键盘重新归 usbhid。
3. **全量门禁**：逐项单独跑，日志放进本片自己的目录；另加 `test-x86-dm`（svm、vmx）；两份 gate 镜像换 DM 并重新 pin。

## 设计模式

- keeper 可以看成 Proxy：它持有和 DM 同一个 usbfs 文件的引用，DM 不在时代替它完成交还。没有引入新的抽象层，DM 内部仍沿用 `pt_give_back` 的顺序。

## RED 之后补定（2026-12-14）

- **何时 fork**：拿到接口而 keeper 还没起时（`usb_pt_new` 成功或 `pt_back` 成功）用普通 `fork()` 起一个。端口路径借出、开始时没插上的设备，等第一次 `pt_back` 才起。fork 发生在 `launch_create` 映射 guest 内存之前，keeper 不复制 guest 内存。
- **keeper 里**：关掉 ≥3 的所有 fd，只留自己那端 socket；0–2 保留，让它的输出和 DM 去同一个地方。EOF 时按 `pt_give_back` 的顺序交还它持有的设备，然后 `_exit`；收到“done”直接 `_exit`。用 `_exit` 免得继承来的 stdio 缓冲被刷两次。
- **通道**：`socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC)`，DM 发送带 `MSG_NOSIGNAL`，fd 用 `SCM_RIGHTS` 传。消息格式是内部的。
- **消息**：借出或 `pt_back` 成功后发 hold（fd 加接口号）；`pt_lost` 和 `pt_give_back` 里发 drop；`usb_pt_release_all` 交还完之后发 done，然后关掉 DM 这端，复位状态，下次借出再起一个新的 keeper。
- **fork 或 socketpair 失败**：stderr 恰好一行，借出照常成功。
- **gate**：借出 Service VM 键盘的 DM 用一个 FIFO 当 `--kernel`，建好 VM2 后阻塞在打开 FIFO 上，VM2 不会启动。`kill -9` 之后 10 秒内键盘回到 usbhid，`pidof hyper-dm` 为空（keeper 和 DM 同名），再用 `hsm_test` 销毁 VM2。原因：SIGKILL 一个正在运行 VM2 的 DM 后，HSM 的消费者仍挂着，`VM_DESTROY` 会返回 EBUSY；这一片不处理 VM 侧。
- **host 测试**：链接时替换 `fork()`（调用 glibc 的 `_Fork`，可注入失败）；每个用例在子进程里当 DM，测试进程做 subreaper 回收 keeper；伪 usbfs 的 ioctl 记录写进临时文件。

## 门禁后改定（2026-12-14）：不用 AF_UNIX

- **原因**：`da07d49a` 的 test-linux 在 kill 那一步失败。pin 住的 Service VM 内核没有 `CONFIG_UNIX`，`socketpair(AF_UNIX)` 返回 EAFNOSUPPORT，DM 打印退回行后照常借出，`kill -9` 之后键盘没有驱动。不为这一片重编 gate 内核。
- **改为**：keeper 不再持有 usbfs fd，只记“哪个节点、哪些接口”。
    - 通道改成 `pipe2(O_CLOEXEC)`：DM 持写端，keeper 持读端。消息是定长结构，小于 `PIPE_BUF`，每次写都是原子的：HOLD {key、当前 usbfs 节点路径、接口号}，DROP {key}。读到 EOF 表示 DM 死了或关了写端。
    - EOF 时 DM 的 usbfs 文件可能还没释放（`exit_files` 按 fd 顺序关）。keeper 先等到 `getppid()` 不再是 fork 前记下的 DM pid（`do_exit` 在 `exit_notify` 改父进程之前已经跑完 `exit_files` 和 `exit_task_work`，也就是 `usbdev_release`），有上限；然后对每个设备打开节点，逐个接口 `USBDEVFS_CONNECT`。内核已经释放了接口，不需要 RELEASEINTERFACE。
    - 去掉 DONE：正常退出时 `pt_give_back` 已经逐个 DROP，`release_all` 关掉写端，keeper 读到 EOF、手里没有设备，直接退出。
    - 审查第 1 条（guest 内存 `MADV_DONTFORK`）、第 4 条（`dprintf`）保留；第 3 条改为 keeper 关掉管道的写端。

## 审查后补定（2026-12-14）

- **guest 内存 `MADV_DONTFORK`**：`vm_setup_memory` 在两处 guest 内存 `mmap` 之后各做一次 `madvise(MADV_DONTFORK)`（launch 路径的私有匿名内存、HSM 的 `MAP_SHARED` 映射），做法同 QEMU。原因：keeper 不一定在 `launch_create` 之前 fork，按端口路径借出、开始时空着的端口等到第一次 `pt_back` 才起，fork 失败后下一次借出也会再试，这时 VM 可能已经在跑。guest 内存是 `MAP_PRIVATE | MAP_POPULATE`，HSM 用 `FOLL_LONGTERM` pin 住；6.12 的 fork 对 pin 住的私有页不共享，逐页复制（`folio_needs_cow_for_dma`），hugetlb 时 fork 还可能失败。HSM 的共享映射 fork 不复制，但 keeper 会一直引用它。`madvise` 失败打印一行，DM 照常运行。没有测试覆盖（host 测试不走 `vm_setup_memory`），审查接受。
- **去掉 DONE**：正常退出时 `pt_give_back` 已经逐个 DROP，`usb_pt_release_all` 关掉写端，keeper 读到 EOF、手里没有设备就退出。`kp_exit`（`o.n == 0`）由此测到 `pt_give_back` 里的 DROP。
- **keeper 关掉管道的写端**：子进程在进 keeper 循环之前先 `close` 写端。DM 的 fd 0–2 关着时写端编号可能 ≤2，`close_range(4, …)` 关不到它，keeper 自己拿着写端就永远等不到 EOF。
- **keeper 里不拿 stdio 和 locale 的锁**：DM 有 virtio-blk 的 worker 线程时，fork 出来的 keeper 只剩一个线程，别的线程拿着的锁永远不会放。keeper 的错误行用 `dprintf(2, …)` 和 `strerrordesc_np`（glibc ≥2.32，两套工具链都有）。
- **等 DM 的认领消失，不等 `getppid()`**：
    - 原来的假设是“`exit_notify` 改父进程之前，`exit_files` 和 `exit_task_work`（`usbdev_release`）已经跑完”。DM 有多线程时不成立：fd 表的最后一个引用可能由正在退出的 worker 线程放掉；`exit_notify` 里 `find_alive_thread` 跳过 `PF_EXITING` 的线程，keeper 会被提前改父进程；`task_work` 后进先出，`pipe_release`（EOF）可能先于 `usbdev_release`。这时 `USBDEVFS_CONNECT` 返回 `-EBUSY`（`devio.c` 约 2363 行），`connect_all` 把 EBUSY 当成“兄弟接口的驱动已经接走”而不报，结果没有驱动绑定。
    - 改为：keeper 对每个接口先轮询 `USBDEVFS_GETDRIVER`，答 `usbfs` 就每 10 ms 再问一次，所有接口合计最多 5 s；`ENODATA`（没有驱动）或别的回答就继续。5 s 后仍是 `usbfs` 的接口打印一行 `still claimed`，然后照样 `CONNECT`。
    - 假 usbfs：`DISCONNECT_CLAIM` 成功时在该次打开上加共享 `flock`，`RELEASEINTERFACE` 成功时解开；`GETDRIVER` 在 keeper 自己那次打开上试 `LOCK_EX | LOCK_NB`，拿不到就答 `usbfs`。认领者的文件随进程关闭，锁就消失，和内核的行为一致。
- **SIGPIPE**：keeper 第一次起来时 `signal(SIGPIPE, SIG_IGN)`，之后对整个 DM 生效：写一个已关闭的 stdout 也变成返回 EPIPE，不再杀掉 DM。DM 里没有别的代码依赖 SIGPIPE，也不 exec。
