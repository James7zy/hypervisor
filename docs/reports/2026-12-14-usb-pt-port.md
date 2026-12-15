# USB 直通按端口路径借出，DM 启动时设备可以不在：切片报告

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）的已知缺口“借出 DM 启动时不存在的设备”，来自[插回报告](2026-12-14-usb-pt-replug.md)。设计见 [spec](../superpowers/specs/2026-12-14-usb-pt-port.md)。

## 为什么要做

- `--vusb-pt` 原来只接受 usbfs 节点（`/dev/bus/usb/BBB/DDD`）。设备号每次插拔都会变，用户得先查出当前节点。
- 设备必须在 DM 启动时已经插着，否则打不开节点，DM 退出。
- ACRN 按物理端口映射（`--s xhci,1-2`，`pci_xhci_parse_bus_port` 和 `native_ports[]`）：端口启动时可以是空的，之后插上什么就接上什么。
- 插回切片已经实现了按端口路径匹配 uevent、重新拿下接口、经 `attach` 钩子接回 xHCI 的整条路径，缺的只是“一开始就不在”。

## 改了什么

| commit | 内容 |
|---|---|
| `3561e485` | usb_pt 接受端口路径；端口空着时借出一个“不在”（absent）的设备；xHCI 为它保留端口；`main.c` 打印 absent 一行。6 个文件，+151/-41。 |
| `d1595e33` | host 测试：xhci_test 918 条断言。Linux gate 场景 6 改为按端口路径借出，并新增“端口空着时启动 DM”一段。两份 gate initramfs 重新 pin。 |

### 设计

- **参数分流**：含 `/` 的参数按 usbfs 节点处理（照旧）；否则必须是端口路径 `B-P[.P…]`，每段是从 1 起、无前导零的数，总长小于 32 字节，否则在读 sysfs 之前返回 EINVAL。
- **sysfs**：用 `open` 和 `read` 读 `/sys/bus/usb/devices/usb<B>/speed`（读不到就返回 NULL，errno 取读的错误），再读 `<端口路径>/busnum`、`devnum`。
    - **设备在**：打开 `/dev/bus/usb/%03ld/%03ld`，按节点借出的原流程（`pt_take`、`dm_add_fd_ev`）借出，端口路径直接取参数。
    - **设备不在**（`busnum` 是 ENOENT）：设备 `fd = -1`、`gone = 1`、`absent = 1`，速度按根集线器判断（≥ 5000 是 SuperSpeed，否则高速），挂到借出链表，不登记 DM fd 事件源，不打印。
- **先监听**：按端口路径借出时，在读 `busnum` 之前调 `pt_listen` 打开 uevent socket，读完之后才插上的设备也能被听到。socket 打不开时，不在的设备不借出（它的插入永远听不到）；在的设备照常借出。`pt_listen` 失败后下次调用重试。
- **xHCI**：`struct usb_dev` 加 `int absent`，由设备设置。`xhci_attach` 遇到 absent 设备只记 `left[port-1] = u`（与 `xhci_detach` 留下的记录相同），PORTSC 保持 PP|RxDetect，不置 CSC、不发事件；钩子照常设置。端口的 `dev_at` 或 `left[]` 被别的设备占着时返回 `-EBUSY`。
- **第一次插上**：`pt_back` 遇到旧 fd 为 -1 时不 `dup3`，直接留用新 fd，并第一次 `dm_add_fd_ev(fd, POLLOUT, pt_reap, p)`；之后再拔插照旧 `dup3` 到这个 fd，DM 事件源数量不变。借出失败时交还已拿的接口、关掉新文件，设备保持不在，等下一个 uevent。
- **退出时归还**：从未插上的设备处于 gone 状态，`usb_pt_release_all` 跳过，不调任何 usbfs。
- **日志**：`main.c` 打印 `dm: vm2 usb <端口路径> on port N, absent`，插上后 usb_pt 打印已有的 `dm: usb-pt <端口路径> back on /dev/bus/usb/BBB/DDD`。

```mermaid
sequenceDiagram
    participant DM as DM main
    participant PT as usb_pt
    participant X as xHCI
    participant Q as QEMU (QMP)
    participant K as Service VM 内核
    participant G as VM2
    DM->>PT: usb_pt_new("2-2")
    PT->>K: 读 usb2/speed
    PT->>K: pt_listen：打开 uevent socket
    PT->>K: 读 2-2/busnum：ENOENT
    PT-->>DM: absent 设备（fd -1，SuperSpeed）
    DM->>X: xhci_attach(port 3)
    X->>X: left[2] = u，端口保持空
    DM->>DM: 打印 "on port 3, absent"
    Q->>K: device_add usb-storage
    K-->>PT: uevent add 2-2，DEVNAME
    PT->>PT: pt_back：打开节点，拿接口
    PT->>DM: dm_add_fd_ev(新 fd)，第一次登记
    PT->>X: attach(u)
    X->>G: 端口 3 连上，Port Status Change Event
    G->>X: 端口复位、Enable Slot、Address Device，枚举
```

## 验证

- **host 测试**：`xhci_test` 918 条断言（上一片 835 条），ASan/UBSan 构建（`ASAN_OPTIONS=detect_leaks=0`）同样全过。sysfs 由 `open` 的假实现给出：`/sys/` 下的路径打开成一个装着表里数值的 pipe，其他路径 ENOENT。覆盖：
    - 非法端口路径（含 `2-03`、`02-3`、`2-0`）返回 EINVAL 且不读 sysfs；含 `/` 的参数走节点；总线没有根集线器返回 ENOENT；
    - 设备在：从 `002/004` 借出，结果与按节点借出相同，消失时以端口路径命名；
    - 设备不在：absent，速度随根集线器，无文件、无事件源、无输出；xHCI 端口为空、复位后仍为空；端口留给它，别的设备 `-EBUSY`；退出时不调 usbfs；
    - 它是第一个打开 uevent socket 的（`nl_nsock` 0 → 1，且在读 `busnum` 之前）；socket 打不开时借出失败（EAFNOSUPPORT）；
    - 第一次插上时 claim 失败：交还接口 0、关掉文件、不登记事件源、端口仍空；随后的 `bind` uevent 借出它：一个事件源、一个 Port Status Change Event，guest 照常枚举；再拔插走 `dup3`，事件源不变。
- **RED**：RED 提交 `2a9e605e` 编到 fc922558 的源码上，先是编译错误（`struct usb_dev` 没有 `absent`）。只给头文件加上这个字段再运行，第一批非法参数断言全部失败，之后设备在的情况也失败，函数提前返回：

```
error: 'struct usb_dev' has no member named 'absent'      （4 处）
FAIL tests/host/xhci_test.c:2212: usb_pt_new(bad[k]) == NULL && errno == EINVAL      （13 次）
FAIL tests/host/xhci_test.c:2229: u != NULL && nl_nopen == opens + 1 && pt_claimed == 3 && pt_nclaim == 2
xhci FAIL (855 assertions)
```

  （RED 作者的原始运行输出没有存档；以上是写本报告时按同样方法重现的。）
- **审查修正的 RED**：新断言加上后，在实现里逐项撤回一处修正，确认对应断言失败（同一份 918 条测试）：

| 撤回的修正 | FAIL 行数 | 先失败的断言 |
|---|---|---|
| 读 `busnum` 之后才监听 | 1 | 监听早于读 `busnum`（`sys_heard == 1`） |
| 没有监听也借出不在的设备 | 1 | socket 打不开时借出失败 |
| `pt_listen` 失败后不再重试 | 6（只跑到 811 条） | absent 借出打开 socket |
| `xhci_attach` 不查 `left[]` | 14 | 别的设备 `-EBUSY` |
| 端口路径允许前导零和 0 | 6 | 5 个新非法参数，外加“不读 sysfs” |
| 第一次插上失败时不关文件 | 2 | 最小空闲 fd 不变 |
| 第一次插上时先登记事件源 | 17 | 事件源数量、端口仍空 |

  整体回到修正前的实现（`7f6665e4`）：13 行 FAIL 后段错误（socket 从未打开，后面的 uevent 无从投递）。
- **Linux gate 场景 6**：
    - 按端口路径借出 U 盘（`basename` 取自它的 sysfs 目录，这里是 `2-2`），DM 日志里是 `dm: vm2 usb 2-2 on port 3`，原有的读写、拔出、插回断言不变；
    - 之后再 `device_del` 一次，等端口从 Service VM 的 sysfs 消失，用同一端口路径启动 DM；VM2 加载驱动后端口 3 没有设备；QMP `blockdev-add`、`device_add`（`usbstick3`，QEMU 端口 2）插上后，VM2 识别出新 SuperSpeed 设备、出现 `/dev/sda`、读到 Makefile 写的内容和之前写入的内容；DM 退出码 0，日志有 `on port 3, absent` 和 `back on` 两行。
- **x86**：没有 USB 直通场景；DM 在 x86 上只编译、换进 gate 镜像，`test-x86-dm` 通过。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `60a4723d` → `f0db2687` | `/hyper-dm` `c0d20c8f` |
| x86 | `b13bbc3c` → `2e9b9557` | `bin/hyper-dm` `ebabd6d8` |

- develop 的旧镜像留作 `*.pre-portdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。
- 镜像换了两次：GREEN 之后一次（`0ef77f6c` / `ef3e100d`），审查修正改了 DM 后又换一次；两次都从 DM 文件取回校验与构建产物一致。

### 关卡② 证据

日志在 `hv-artifacts/rk3588-gates/ptport/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`，每项之前都校验通过）。

- **候选 `ec4e90a2`**（审查修正之前）：test-linux rc=0（335 s，`linux.log.ec4e90a2`）；候选被修正取代，其余项未跑。
- **候选 `d1595e33`**，18:50 到 19:15，8 项全部 rc=0：
    - test-linux（309 s），场景 6 一行 `lent by its port path 2-2 on port 3`，以及 `DM started on port path 2-2 with the disk unplugged ...` 一行；
    - host-test（34 s，xhci 918 条断言）；
    - test（56 个 ALL PASS，806 s）；
    - test-x86（svm）和 vmx 下的 test-x86，各 11 项 PASS；
    - rk3588 build；
    - svm 和 vmx 下各一次 `test-x86-dm`。

## 独立审查：PASS，带 minor

| # | 意见 | 处理 |
|---|---|---|
| 1 | 测试没有证明 absent 借出会打开 uevent socket（socket 在更早的用例里已经打开） | 在 `usb_pt` 用例里、节点设备消失之前插入 absent 借出，断言 `nl_nsock` 0 → 1；假 `socket()` 加失败开关，断言 socket 打不开时借出失败 |
| 2 | 第一次插上失败的路径没有测试 | 加了 claim 失败的 `add`，断言交还接口、关掉文件、不登记事件源、端口仍空，再由 `bind` 借出；实现原本就正确，没有发现 bug（撤回测试证明断言有效） |
| 3 | socket 打不开时不在的设备仍被借出，永远等不到 | 改为借出失败；`pt_listen` 返回错误码，失败后可重试 |
| 4 | `xhci_attach` 不检查 `left[]`，另一个设备可以占走留给 absent 设备的端口 | `left[]` 被别的设备占着时返回 `-EBUSY`；`left[p] == u` 除外，因为已有测试会把设备重新挂回它离开的端口 |
| 5 | 端口路径接受前导零和 0 | `number()` 要求首位 1–9，补 5 个非法参数 |
| 6 | 监听晚于读 `busnum`，两者之间插上的设备会被漏掉 | 先 `pt_listen` 再读 `busnum`，测试记录读 `busnum` 时 socket 是否已开 |
| 7 | `digits()` 改写指针参数、循环写法难读 | 改成 `strspn` 实现的 `number()`，循环写成 `while (c != NULL && *c == '.')` |
| 8 | `sys_num` 读失败时返回 EINVAL，丢了 errno | 改为返回 `-errno`（读到 0 字节仍是 EINVAL）。**没有测试**：假 sysfs 是 pipe，`read` 无法失败；为此加一个 `read` 的假实现得不偿失 |

复审（只看修正的增量）：PASS。复审者自己编了 `d1595e33` 的 xhci_test（918 条断言），确认 `pt_listen` 重试最多只开一个 socket、登记一个事件源，`left[p] == u` 的例外安全，每条新断言在撤回对应修正后都会失败。两个不阻塞的 nit 接受不改：

- **端口路径借出先登记 netlink 事件源**：设备在的端口路径借出先占一个事件源（uevent socket），再占 usbfs 文件的那个；`DM_FD_SOURCES` 只剩一个空位时它会失败，按节点借出却能成功。需要同时有 14 个事件源在用，今天的 DM 配置达不到；修它要改 DM，又得换一次镜像、跑一次全量门禁，不值得。
- **借出失败后 netlink 事件源仍登记着**：设备在的端口路径借出在监听之后失败时，socket 和它的事件源不撤销；`main.c` 随即以 1 退出，没有影响。

## 流程

- **新的 subagent 分派 3 次**：RED、GREEN、审查。
- **续派**：GREEN 的开发者续派做镜像换装与 pin、审查修正、第二次换装和本文档；关卡②门禁续派。
- **镜像换了两次**：审查修正改了 DM，第一次换装（`0ef77f6c` / `ef3e100d`）作废；`*.pre-portdm` 备份始终保留 develop 的镜像，没有被第二次换装覆盖。

## 墙钟

- 约 60 分钟，18:24 到约 19:20：
    - 18:24 建分支，18:32 spec 补定；
    - 18:31 RED 提交，18:36 GREEN 提交；
    - 18:39 第一次换镜像、重新 pin（amend 进 test 提交 `ec4e90a2`），之后跑 test-linux 并同时审查；
    - 18:47 审查修正（feat `3561e485`），18:49 第二次换镜像、重新 pin（`d1595e33`）；
    - 关卡② 18:50 到 19:15；
    - 本文档约 19:20。

## 已知缺口

- ~~**身份检查**：端口上插上什么就借出什么，和 ACRN 按端口映射一致。~~ 已解决（按节点借出；按端口路径借出仍是插什么借什么），见[身份报告](2026-12-14-usb-pt-ident.md)。
- **插回到别的物理端口**：不会借出。
- ~~**多个 `--vusb-pt`**：DM 只接受一个。~~ 已解决（最多 3 个），见[多设备报告](2026-12-14-usb-pt-multi.md)。
- **插回时 DM 主循环可能阻塞**：等 Service VM 的 generic driver probe 完成。
- **SIGKILL 或崩溃时不交还接口**：同[归还报告](2026-12-14-usb-pt-rebind.md)。
- **多接口设备的交还**：只在假 usbfs 上测过，gate 的 U 盘只有一个接口。
- **`sys_num` 读失败的返回值**：没有测试（见审查第 8 条）。
- **事件源只剩一个时端口路径借出失败**：按节点借出能成功；需要 14 个事件源在用（见复审 nit）。
- **借出失败后 netlink 事件源不撤销**：DM 随即退出，无害（见复审 nit）。
