# DM 被 SIGKILL 或崩溃时也交还借出的 USB 设备：切片报告

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）[归还报告](2026-12-14-usb-pt-rebind.md)和[换口报告](2026-12-14-usb-pt-follow.md)留下的缺口：“SIGKILL 或崩溃时不交还接口”。设计见 [spec](../superpowers/specs/2026-12-14-usb-pt-keeper.md)。

## 为什么要做

- 正常退出时，`atexit(usb_pt_release_all)` 对每个拿走的接口先 `RELEASEINTERFACE`，再 `USBDEVFS_CONNECT`，Service VM 的驱动重新绑定。
- DM 被 SIGKILL（OOM killer、`kill -9`）或崩溃时 atexit 不执行。内核关闭 usbfs 文件时 `usbdev_release` → `releaseintf` 只释放接口，压掉 uevent，不会重新探测驱动。
- 结果：借出的设备在 Service VM 里一直没有驱动。借出的是 Service VM 的键盘时，Service VM 就没有键盘了。

## 改了什么

| commit | 内容 |
|---|---|
| `f8b496cb` | `usb_pt.c`：keeper（fork、管道、HOLD/DROP、EOF 后等认领消失再 `CONNECT`）；`pt_give_back` 拆出 `connect_all`；`pt_lost`、`pt_give_back` 发 DROP，`usb_pt_new`、`pt_back` 成功后发 HOLD；头注释。`vmmapi.c`：guest 内存 `MADV_DONTFORK`。`usb_dev.h` 注释。3 个文件，+190/-16。 |
| `f2693848` | host 测试：xhci_test 1193 条断言（上一片 1188），新增 keeper 的 7 个用例。Linux gate 场景 6 加 `kill -9` 一段。两份 gate initramfs 重新 pin。4 个文件，+462/-11。 |

### 设计

- **keeper**：拿到接口而 keeper 还没起时（`usb_pt_new` 成功，或 `pt_back` 成功）用普通 `fork()` 起一个。
    - 通道是 `pipe2(O_CLOEXEC)`，DM 持写端，keeper 持读端。子进程先关掉写端，再把读端 `dup2` 到 3、`close_range(4, ~0U)`，只留读端和 0–2；DM 的 HSM fd 等都不留，免得 DM 死后还有人拿着。
    - 不用 `AF_UNIX`：gate 的 Service VM 内核没有 `CONFIG_UNIX`（见下面关卡②第一次失败）。keeper 也就不持有 usbfs 的 fd，只记节点路径和接口号。
- **消息**：定长结构 `struct pt_kept`（op、key、接口数、接口号、节点路径，约 180 字节），小于 `PIPE_BUF`，每次 `write` 都是整条。
    - HOLD：借出或 `pt_back` 成功后发，带当前的 usbfs 节点（插回后是新节点）和拿走的接口号。key 是 DM 里的 `usb_pt` 指针。
    - DROP：`pt_lost`（拔出，旧文件上已没有认领）和 `pt_give_back`（DM 自己交还）里发。
    - 写失败（keeper 已经不在）不处理；keeper 第一次起来时 DM `signal(SIGPIPE, SIG_IGN)`，之后对整个 DM 生效。
- **EOF**：DM 死了，或者 `usb_pt_release_all` 关了写端。
    - 手里没有设备（正常退出时 DM 已经逐个 DROP）：直接 `_exit`。
    - 手里有设备：逐个打开节点，每个接口先轮询 `USBDEVFS_GETDRIVER`，答 `usbfs` 就每 10 ms 再问，合计最多 5 s；然后逐个 `USBDEVFS_CONNECT`。内核关闭 DM 的文件时已经释放了接口，不需要 `RELEASEINTERFACE`。5 s 后仍是 `usbfs` 的接口打印 `dm: usb-pt keeper <节点> interface <n>: still claimed`。
    - 为什么要等：读到 EOF 时 DM 的 usbfs 文件不一定已经释放。DM 有 worker 线程（`--vblk`）时，fd 表最后一个引用可能由正在退出的线程放掉，`task_work` 后进先出，`pipe_release` 可以先于 `usbdev_release`；这时 `CONNECT` 返回 `-EBUSY`，而 EBUSY 本来表示“兄弟接口的驱动已经接走”，会被悄悄忽略。最初用 `getppid()` 判断 DM 已死，同样不可靠（`find_alive_thread` 跳过 `PF_EXITING` 的线程，keeper 会被提前改父进程），审查后换成 `GETDRIVER`。
    - keeper 的错误行用 `dprintf(2, …)` 和 `strerrordesc_np`，不拿 stdio 和 locale 的锁（fork 自多线程的 DM），用 `_exit` 不刷继承来的 stdio 缓冲。
- **fork 或 pipe2 失败**：stderr 恰好一行 `dm: usb-pt keeper: <原因>; given back only on a normal exit`，借出照常成功，下一次借出再试。
- **guest 内存 `MADV_DONTFORK`**：keeper 可能在 VM 已经运行后才 fork（按端口路径借出、开始时空着的端口；fork 失败后再试）。guest 内存是 HSM 用 `FOLL_LONGTERM` pin 住的私有页，6.12 的 fork 会逐页复制，hugetlb 时 fork 还可能失败；HSM 的共享映射虽不复制，keeper 也会一直引用。`vm_setup_memory` 在两处 `mmap` 后都 `madvise(MADV_DONTFORK)`，失败打印一行，DM 照常运行。
- **不加 DM 的 poll 源**：管道不经 `dm_add_fd`，`DM_FD_SOURCES` 不变。
- **设计模式**：keeper 可以看成 Proxy，DM 不在时替它把设备交还给 Service VM 驱动；没有新的抽象层，DM 仍按 `pt_give_back` 的顺序交还，keeper 复用其中的 `connect_all`。

```mermaid
sequenceDiagram
    participant DM as DM
    participant KP as keeper
    participant K as Service VM 内核
    DM->>K: DISCONNECT_CLAIM（借出键盘）
    DM->>KP: fork，pipe2
    DM->>KP: HOLD（/dev/bus/usb/001/002，接口 0）
    Note over DM: kill -9
    K->>KP: 管道 EOF
    K->>K: 关闭 DM 的 usbfs 文件，释放接口（可能晚于 EOF）
    loop 每个接口，合计最多 5 s
        KP->>K: GETDRIVER
        K-->>KP: usbfs，或 ENODATA
    end
    KP->>K: 打开节点，USBDEVFS_CONNECT
    K->>K: usbhid 重新绑定
    Note over KP: _exit，pidof hyper-dm 为空
```

## 验证

- **host 测试**：`xhci_test` 1193 条断言，ASan/UBSan 构建（`ASAN_OPTIONS=detect_leaks=0`）同样全过；`make host-test`、`make dm`、`make dm-x86`、`run_linux_xvm_test.py --self-test` 通过。
    - 做法：链接时替换 `fork()`（调 glibc 的 `_Fork`，可注入失败）；每个用例在测试的子进程里当 DM，测试进程做 subreaper 回收 keeper；各进程的 usbfs 调用写进一个临时文件（keeper 关掉了它没拿到的 fd）；假 usbfs 的 `GETDRIVER` 在认领者的文件还开着时答 `usbfs`（共享 `flock`）。
    - 被杀：keeper 只 fork 一次，对设备的两个接口各 `CONNECT` 一次，在 DM 的最后一次 usbfs 调用之后；不碰 DM 自己交还过的第二个设备；没有多余的 fd。
    - 正常退出：DM 交还一次（4 次调用），keeper 什么都不做。
    - 拔出后被杀：keeper 不碰旧文件。
    - 插回到新节点后被杀：keeper 在新节点上交还。
    - 管道提前关闭、DM 300 ms 后才死：keeper 等到 DM 的认领消失才 `CONNECT`。
    - keeper 先被杀：DM 照常退出（`SIGPIPE` 为默认处理时也不死），自己交还。
    - fork 失败：照常借出，只试一次 fork，stderr 恰好一行。
- **RED**：RED 提交 `b5b145e9` 的测试编到 develop `97cd1d01` 的 `usb_pt.c` 上（在临时目录里编，下面把路径前缀换回了 `tests/host/`）：

```
FAIL tests/host/xhci_test.c:2904: o.forks == 1
FAIL tests/host/xhci_test.c:2905: kp_calls(&o, both, 4, pt_ino)
FAIL tests/host/xhci_test.c:2910: o.forks == 1 && o.n == 0
FAIL tests/host/xhci_test.c:2914: o.forks == 1
FAIL tests/host/xhci_test.c:2918: o.forks == 1
FAIL tests/host/xhci_test.c:2919: kp_calls(&o, both, 4, pt_ino2) && o.stray == 0
FAIL tests/host/xhci_test.c:2923: o.forks == 1
FAIL tests/host/xhci_test.c:2928: (WEXITSTATUS(o.dm) & 2) == 0
FAIL tests/host/xhci_test.c:2929: (WEXITSTATUS(o.dm) & 4) == 0
xhci FAIL (1188 assertions)
```

  - develop 不 fork（`o.forks == 1` 各条、fork 失败时“只试一次”和“一行”），被杀后没有人交还（`kp_calls`）。
  - 之后测试按新机制改过（见下面“测试的改动”），断言数到 1193。
- **测试的改动**（RED 之后，随 GREEN 的返工 amend 进 test 提交）：
    - 期望的 keeper 调用从“2 个 RELEASE + 2 个 CONNECT”改为“2 个 CONNECT”：内核在 DM 的文件关闭时已经释放了接口；
    - `kp_back` 在借出之前就设好假 `/dev` 节点：keeper 在借出时 fork，之后用自己那份数据经假 `open()` 打开新节点；
    - 新增 `early`（keeper 在 DM 最后一次 usbfs 调用之前的调用数）和用例 `kp_late`；
    - 假 usbfs 加 `GETDRIVER`（共享 `flock` 表示认领）。
- **变异**（每个先改一份 `usb_pt.c`，再和测试一起编译运行）：

| 变异 | 结果 |
|---|---|
| 不等 `GETDRIVER` | `FAIL tests/host/xhci_test.c:2978: kp_calls(&o, both, 2, pt_ino) && o.early == 0` |
| `pt_give_back` 不发 DROP | `FAIL tests/host/xhci_test.c:2965: o.forks == 1 && o.n == 0` |
| keeper 留着写端（`dup2` 到 fd 1000，`close_range(4, 999)`） | `FAIL :2958 killed(o.dm) && !o.left` 起一串：等不到 EOF，5 s 后被测试杀掉 |
| 只去掉子进程里显式的 `close` 写端 | 通过：测试里 fd 0–2 开着，写端 ≥3，`close_range` 照样关掉；测不到 |
| 不做 `MADV_DONTFORK` | 没有测试：host 测试不走 `vm_setup_memory` |

  - 中间版本（`getppid()` 等待）时，“不等 `getppid()`”的变异在 `kp_late` 上失败。
- **Linux gate 场景 6**：借出 Service VM 键盘的 DM 用一个 FIFO 当 `--kernel`，建好 VM2 后阻塞在打开 FIFO 上，VM2 不会启动。`kill -9` 之后 10 秒内键盘回到 usbhid，`pidof hyper-dm` 为空（keeper 和 DM 同名），再用 `hsm_test` 销毁 VM2。用 FIFO 是因为 SIGKILL 一个正在运行 VM2 的 DM 后，HSM 的消费者仍挂着，`VM_DESTROY` 返回 EBUSY，这一片不处理 VM 侧（见已知缺口）。
- **x86**：没有 USB 直通场景；DM 在 x86 上只编译、换进 gate 镜像，`test-x86-dm` 覆盖。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `5c3b27e5` → `12b9c84f` | `/hyper-dm` `657aa279` |
| x86 | `a9224bbb` → `9a18de37` | `bin/hyper-dm` `442d1a34` |

- develop 的旧镜像留作 `*.pre-keeperdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`），中间几次换装都没有覆盖它。
- 中间镜像：
    - `da07d49a`（socket 版）：arm64 `219179a1`、x86 `90683fc9`（DM `114ba679` / `b333f490`）；
    - 第一轮审查修正后的 socket 版：arm64 `1d70bcc5`、x86 `b94ffee0`（DM `bc1a24e3` / `3c44305c`），没有 pin，门禁没用过；
    - `6feaac13`（管道 + `getppid()`）：arm64 `24f9bbf1`、x86 `41ecdd45`（DM `777fad1f` / `f37eec46`）。
- 每次都从镜像里取回 DM，确认与构建产物逐字节相同。

### 关卡② 证据

日志在 `hv-artifacts/rk3588-gates/ptkeeper/`（`sum`、各项 `*.log`，旧候选的 `linux.log.<commit>`、`dm-build.<commit>.log`，镜像校验在 `pins.log`）。

- **候选 `da07d49a`**（socket 版），test-linux rc=2（231 s），之后各项停跑。场景 6 的 kill 那一段失败：

```
AssertionError: ('1-1:1.0 not given back to usbhid after kill -9', 'D:\nP: end\nHSM: vm0 destroy rc 0\n', 'D: ../../../../../../../../bus/usb/drivers/usbfs\ndm: vm2 usb xhci at 00:01.0\ndm: usb-pt keeper: Address family not supported by protocol; given back only on a normal exit\ndm: vm2 usb /dev/bus/usb/001/002 on port 1\ndm: vm2: RAM in 2 MB pages\ndm: vm2 created, 128 MB at 0x40000000\ndm: vm2 affinity 3,2\n')
make: *** [Makefile:2372: test-linux] Error 1
```

  - 原因：pin 住的 Service VM 内核没有 `CONFIG_UNIX`，`socketpair(AF_UNIX)` 返回 EAFNOSUPPORT；DM 按设计打印退回行、照常借出，`kill -9` 之后没有 keeper，键盘没有驱动（`D:` 为空）。不为这一片重编 gate 内核，通道改成管道。
- **候选 `6feaac13`**（管道 + `getppid()` 等待），test-linux rc=0（346 s），场景 6 有这一行：

```
A DM killed (SIGKILL) holding the Service VM's keyboard, VM2 created and not started: the keyboard given back to usbhid, no hyper-dm process left, VM2 destroyed
```

  - 之后在 host-test 之前停跑（STOP 文件）：第二轮审查指出 `getppid()` 的等待在多线程 DM 上不可靠，候选作废。
- **候选 `f2693848`**（最终），22:36 到 23:03，8 项全部 rc=0，镜像校验每次都通过：
    - test-linux（340 s，`linux.log`），场景 6 有上面同样的一行；
    - host-test（37 s，xhci 1193 条断言）；
    - test（ALL PASS，806 s）；
    - test-x86（svm，110 s）和 vmx 下的 test-x86（112 s）；
    - rk3588 build（8 s）；
    - svm 和 vmx 下各一次 `test-x86-dm`（102 s、51 s）。

## 独立审查

| 轮 | 结论 | 意见与处理 |
|---|---|---|
| 1（`da07d49a`） | PASS，4 条 minor，全部采纳 | ① 运行中 fork 的 keeper 会复制 pin 住的 guest 内存（hugetlb 时 fork 可能失败）→ guest 内存 `MADV_DONTFORK`；② DONE 多余，DROP 已经清空 keeper → 去掉，`kp_exit` 由此测到 DROP；③ fd 0–2 关着时 DM 那端可能 ≤2，躲过 `close_range(4)` → 子进程先关掉它；④ keeper 的错误行不拿 stdio 锁 → `dprintf` |
| 2（`6feaac13`，管道重做） | PASS，1 条 medium + 3 条 nit，全部采纳 | medium：多线程 DM 上 `getppid()` 可能先变、`usbdev_release` 后到，`CONNECT` 得 EBUSY 被忽略 → 改为轮询 `GETDRIVER`，超时打印一行，假 usbfs 跟着模拟认领；nit：`strerrordesc_np`；SIGPIPE 的注释写明对整个 DM 生效；`MADV_DONTFORK` 没有测试要在报告里写明 |
| 3（`f2693848`） | PASS | 无新意见 |

- 每轮修正都 amend 进原来的两个提交，保持 feat 在 test 之前、各一个提交（feat `53e82f2d` → `7e099664` → `7baef92a` → `f8b496cb`，test `da07d49a` → `3ef01591` → `6feaac13` → `f2693848`）。
- 管道重做是 `da07d49a` 门禁失败后定的，不是审查意见；重做时第 1、2、4 条保留，第 3 条改为“keeper 关掉管道的写端”。

## 流程

- **新的 subagent 分派 2 次**：RED、GREEN。
- **续派**：审查三轮；关卡②门禁三次（`da07d49a`、`6feaac13`、`f2693848`）；GREEN 的开发者续派做第一轮审查修正、管道重做、第二轮审查修正、四次镜像换装与 pin，以及本文档。

## 墙钟

- 约 21:52 开始：
    - 22:06 RED 提交，22:11 GREEN 提交，22:12 换镜像、重新 pin（`da07d49a`），约 22:13 起跑关卡②，同时审查；
    - 22:17 test-linux 在 kill 那一段失败（没有 `CONFIG_UNIX`）；
    - 22:18 第一轮审查修正，22:25 管道重做（`6feaac13`），约 22:27 关卡②再跑；
    - 22:32 第二轮审查修正（`GETDRIVER`），关卡②在 test-linux 通过后停跑；
    - 22:36 镜像再换、pin（`f2693848`），关卡②第三次起跑；
    - 关卡② 22:36 到 23:03；
    - 本文档约 23:05。总共约 75 分钟。

## 已知缺口

- **keeper 和 DM 一起被杀**（例如 `kill -9` 整个进程组、OOM killer 先杀 keeper）：退回到原来的行为，设备没有驱动。
- **VM 侧**：SIGKILL 一个正在运行 VM2 的 DM 后，HSM 的消费者仍挂着，`VM_DESTROY` 返回 EBUSY；gate 因此用一个不启动的 VM2。这一片只管 USB 设备。
- **别的进程也用 usbfs 认领了同一个接口**：keeper 等满 5 s，打印 `still claimed`，`CONNECT` 得 EBUSY。
- **keeper 最多记 8 个设备**（`PT_KEPT`，`shortcut:`）：main.c 最多借 3 个。
- **`MADV_DONTFORK` 没有测试**：host 测试不走 `vm_setup_memory`，审查接受。
- **身份可以被冒充**（按设计）：同[换口报告](2026-12-14-usb-pt-follow.md)。
- **多接口设备的交还**：只在假 usbfs 上测过，gate 的键盘只有一个接口。
