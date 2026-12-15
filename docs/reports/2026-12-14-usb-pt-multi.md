# 一个 DM 同时借出多个 USB 设备：切片报告

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）的已知缺口“只能有一个 `--vusb-pt`”，来自[端口路径报告](2026-12-14-usb-pt-port.md)。设计见 [spec](../superpowers/specs/2026-12-14-usb-pt-multi.md)。

## 为什么要做

- `main.c` 只接受一个 `--vusb-pt`，第二个按未知参数处理。设备的端口也是写死的：高速接 xHCI 2 号端口，SuperSpeed 接 3 号端口。
- 同一个 VM2 想用 Service VM 的两个 U 盘（或一个 U 盘加一个键盘）时做不到。
- usb_pt 本身已经按多设备写：借出的设备在链表 `pt_lent` 里，uevent 逐个按端口匹配，退出时逐个交还。`xhci_attach` 已经拒绝被占的端口。缺的只是参数和端口分配。
- ACRN 按物理端口一一映射到虚拟端口，数量只受虚拟根集线器的端口数限制。

## 改了什么

| commit | 内容 |
|---|---|
| `55c04be0` | `xhci_attach_free`；`main.c` 最多 3 个 `--vusb-pt`；`DM_FD_SOURCES` 15 → 17；同一端口不借两次。6 个文件，+56/-20。 |
| `7c707f39` | host 测试：xhci_test 996 条断言。Linux gate 的 Service VM 多挂一个 U 盘，场景 6 加“两个盘同时借出”一段。两份 gate initramfs 重新 pin。 |

### 设计

- **`xhci_attach_free(d, u)`**（xhci.c）：按速度分组，低速、全速、高速试 1、2 号端口，SuperSpeed 试 3、4 号端口，依次调 `xhci_attach`，遇到 `-EBUSY` 换下一个。返回分到的端口号；两个都被占（有设备，或留给一个会回来的设备）时返回 `-EBUSY`，设备不挂任何钩子。`xhci_attach` 的其他错误原样返回。
- **`main.c`**：`--vusb-pt` 最多给 3 次，存进数组，第 4 个走 `usage()`。上限写成数组长度，不重复写 3。按参数顺序逐个 `usb_pt_new`、`xhci_attach_free`；失败时打印 `dm: vm%ld usb <arg>: <strerror>`，关掉 VM，退出码 1；成功时打印原来的 `dm: vm%ld usb <arg> on port N[, absent]`。
    - 3 只是参数个数的上限，实际受端口数限制：每组速度 2 个端口；有平板（`--vusb-tablet`，固定在 1 号）时，高速设备只剩 2 号。
- **`DM_FD_SOURCES` 15 → 17**：带全部设备类型的 VM 已经占 13 个事件源；借出的 USB 设备每个占 1 个（它的 usbfs 文件），最多 3 个；所有设备共用 1 个 uevent socket。13 + 3 + 1 = 17。spec 原来写“不改上限”，RED 之后补定作废：不提上限，全设备 VM 借出第 2 个设备就会失败。`dm.c` 的事件源注释同步改写，uevent socket 在“有设备消失或按端口路径借出时”打开。
- **同一设备不借两次**（审查第 1 条）：`usb_pt_new` 在拿接口之前检查端口，和已借出、未交还的设备相同就返回 `-EBUSY`。端口路径在读 sysfs 之前查；usbfs 节点在查出端口之后、`pt_take` 之前查。已交还的设备不算，读不出端口的节点不查。
- usb_pt 头注释的 `ponytail:` 改为：最多借出 3 个（`main.c` 的 3 个 `--vusb-pt`），受控制器上同速度空闲端口数限制。

```mermaid
sequenceDiagram
    participant M as main.c
    participant P as usb_pt
    participant X as xHCI
    M->>P: usb_pt_new("2-2")
    P-->>M: 设备 a（在，SuperSpeed）
    M->>X: xhci_attach_free(a)
    X->>X: xhci_attach(3)：0
    X-->>M: 3
    M->>P: usb_pt_new("2-3")
    P-->>M: 设备 b（SuperSpeed）
    M->>X: xhci_attach_free(b)
    X->>X: xhci_attach(3)：-EBUSY
    X->>X: xhci_attach(4)：0
    X-->>M: 4
    M->>P: usb_pt_new("2-2")（同一设备再借）
    P-->>M: NULL，errno EBUSY（不调 usbfs）
    M->>M: 打印错误，关 VM，退出码 1
```

## 验证

- **host 测试**：`xhci_test` 996 条断言（上一片 918 条），ASan/UBSan 构建（`ASAN_OPTIONS=detect_leaks=0`）同样全过。
    - **按速度分配端口**（`free_ports`）：没有平板时，高速设备拿 1，全速设备拿 2，第 3 个被拒（`-EBUSY`，不在控制器上、没有钩子）；SuperSpeed 拿 3，拔出后 3 号仍留给它，下一个拿 4，第 3 个被拒。平板在 1 号时，高速设备拿 2，下一个被拒；一个还没插上的 SuperSpeed 设备占住 3，下一个拿 4。
    - **两个设备同时借出**（`pt_two`）：假 usbfs 能区分第二个设备的文件，有自己的拔出开关，并记下每次调用落在哪个文件上。一个按节点借出（端口 2-1），一个按端口路径 2-4 借出且还没插上，分别落在 3、4 号端口。后者的 `add` uevent 只接上 4 号端口。两个设备各自枚举，控制传输各走自己的文件。第二个拔出再插回时，3 号端口的 PORTSC、第一个设备在途的 URB 和它的 DM 事件源都不变，那个 URB 随后完成给 guest。两个都拔出后，各自的 `add` 只接回自己。退出时各自从新文件交还两个接口。
    - **重复借出**：两个设备借出后，再借第一个的节点、第二个的端口路径、第二个端口上的一个节点，都返回 NULL、errno EBUSY；没有 usbfs 调用，没有新的 claim，没有新的事件源。
- **RED**：RED 提交编到 develop `196a8b47` 的源码上，先是编译错误（`xhci_attach_free` 不存在）。RED 作者补一个总返回 `-EBUSY` 的桩后运行：34 行 FAIL，第一行在 `xhci_test.c:2384`，结果 `xhci FAIL (993 assertions)`。
- **审查第 1 条的 RED**：新断言加上之后，在修正前的 feat（`56e77ef6`）上运行：

```
FAIL tests/host/xhci_test.c:2460: usb_pt_new(pa) == NULL && errno == EBUSY
FAIL tests/host/xhci_test.c:2462: usb_pt_new("2-4") == NULL && errno == EBUSY
FAIL tests/host/xhci_test.c:2465: usb_pt_new(pa) == NULL && errno == EBUSY
FAIL tests/host/xhci_test.c:2467: pt_nioctl == n && pt_nclaim == 2 && pt_nadd == nadd && pt_watched == a_fd
FAIL tests/host/xhci_test.c:2480: out_is(f, out, "dm: usb-pt 2-4 back on /dev/bus/usb/002/007\n")
FAIL tests/host/xhci_test.c:2481: nl_nopen == opens + 1 && pt_nadd == nadd + 1 && pt_watched != a_fd && pt_on == 1
xhci FAIL (996 assertions)
```

  后两行是重复借出成功之后的连带失败。夹具的改动（下一条）单独在修正前的代码上不引起任何失败。
- **测试夹具**：旧用例反复借出同一个临时文件，假 sysfs 链接默认给出端口 `1-1`，加了重复检查后第二次借出就被拒，`usb_pt` 用例里 `xhci_attach(d, 4, NULL)` 段错误。端口名默认改为空（读不出端口，不查重复）；第二个空端口借出从 `1-1` 改成 `1-2`（同一条总线，同样是高速）。断言本身没有放宽。
- **Linux gate 场景 6**：Service VM 的 QEMU 多挂一个 U 盘（QEMU 端口 3，1 MiB 的 `hyper-usb-two`，serial `hyper-usb-two`，文件由 `linux-gate-images` 写出）；原来按单盘查找的步骤跳过它。DM 用两个 `--vusb-pt` 端口路径借出两个盘：VM2 的 usb-storage 绑定两个，4 MiB 和 1 MiB 的盘各自读出自己的内容，DM 退出码 0，两个盘在 3、4 号端口。
- **x86**：没有 USB 直通场景；DM 在 x86 上只编译、换进 gate 镜像，`test-x86-dm` 通过。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `f0db2687` → `da35e56c` | `/hyper-dm` `48185005` |
| x86 | `2e9b9557` → `79bcf729` | `bin/hyper-dm` `3f7f5442` |

- develop 的旧镜像留作 `*.pre-multidm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。
- 镜像换了两次：GREEN 之后一次（`838c7a4b` / `146b66d3`），审查修正改了 DM 后又换一次；第二次从已装的镜像出发，没有覆盖 `*.pre-multidm`。两次都从镜像里取回 DM，确认与构建产物逐字节相同。

### 关卡② 证据

日志在 `hv-artifacts/rk3588-gates/ptmulti/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`：除 host-test 和 rk3588 build 外，每项之前都校验通过）。

- **候选 `52a28f06`**（审查修正之前）：test-linux rc=0（338 s，`linux.log.52a28f06`），场景 6 新的一行：

```
VM2 with two Service VM USB disks lent at once, 2-2 on port 3 and 2-3 on port 4: usb-storage bound to both, /dev/sda 4 MiB and /dev/sdb 1 MiB each read as its backing file holds; powered off
```

  候选被修正取代，其余项未跑。
- **候选 `7c707f39`**，19:43 到 20:09，8 项全部 rc=0：
    - test-linux（322 s），场景 6 同样有上面那行两个盘同时借出；
    - host-test（34 s，xhci 996 条断言）；
    - test（ALL PASS，806 s）；
    - test-x86（svm，110 s）和 vmx 下的 test-x86（111 s）；
    - rk3588 build（5 s）；
    - svm 和 vmx 下各一次 `test-x86-dm`（101 s、51 s）。

## 独立审查：PASS，带 minor

| # | 意见 | 处理 |
|---|---|---|
| 1 | 同一设备可以借两次（`--vusb-pt 2-1 --vusb-pt 2-1`，或节点加同一设备的端口路径）：第二次 `USBDEVFS_DISCONNECT_CLAIM` 抢走第一个文件的接口 | 借出前按端口查重，返回 `-EBUSY`，不拿接口（见设计）；加 3 条断言，RED 见上 |
| 2 | 文档里的数字和端口描述（current-architecture 的 15、固定端口） | 本文档所在的 docs 提交 |
| 3 | `dm.c` 注释说 uevent socket 只在设备消失后打开，按端口路径借出时也会打开 | 注释改写 |
| 4 | `main.c` 里字面量 3 出现两次 | 上限写成数组长度 |

复审（只看修正的增量）：PASS。复审者自己编了 `7c707f39` 的 xhci_test（996 条断言）：

- **跳过已交还的设备**：在 DM 里不会生效（所有 `--vusb-pt` 都在主循环之前借出，`released` 只由交还设置），但再借出的用例需要它：去掉它，`xhci_test.c:2263` 失败。
- **被拒的节点借出**：不拿接口、不登记事件源。把检查挪到 `pt_take` 之后，2467 行失败；去掉任一处检查，2460、2462、2465 行失败。
- **夹具默认端口名为空**：没有放宽任何断言，还新覆盖了 `pt_find_port` 读不到名字的路径（消失时打印 `?`）。
- 第 3、4 条的处理正确；唯一未完成的是 current-architecture 里的 15，由本提交补上。

## 流程

- **新的 subagent 分派 2 次**：RED、GREEN。
- **续派**：审查和关卡②门禁续派；GREEN 的开发者续派做镜像换装与 pin、审查修正、第二次换装和本文档。
- **镜像换了两次**：审查修正改了 DM，第一次换装（`838c7a4b` / `146b66d3`）作废；`*.pre-multidm` 一直是 develop 的镜像。
- **门禁 runner 误杀**：候选 `52a28f06` 被取代时，runner 停下后留下一个孤儿 `make host-test`，被它自己的属主用 SIGKILL 杀掉（`host.log.killed-52a28f06`）。runner 现在改为看到 STOP 文件就停。

## 墙钟

- 约 55 分钟，19:19 到约 20:15：
    - 19:19 建分支，19:29 RED 提交和 spec 补定；
    - 19:32 GREEN 提交，19:34 第一次换镜像、重新 pin（`52a28f06`），之后跑 test-linux 并同时审查；
    - 19:40 审查修正（feat `55c04be0`），19:42 第二次换镜像、重新 pin（`7c707f39`）；
    - 关卡② 19:43 到 20:09，同时复审；
    - 本文档约 20:15。

## 已知缺口

- ~~**身份检查**：端口上插上什么就借出什么，和 ACRN 按端口映射一致。~~ 已解决（按节点借出；按端口路径借出仍是插什么借什么），见[身份报告](2026-12-14-usb-pt-ident.md)。
- **插回到别的物理端口**：不会借出。
- **插回时 DM 主循环可能阻塞**：等 Service VM 的 generic driver probe 完成。
- **SIGKILL 或崩溃时不交还接口**：同[归还报告](2026-12-14-usb-pt-rebind.md)。
- **多接口设备的交还**：只在假 usbfs 上测过，gate 的 U 盘只有一个接口。
- **事件源只剩一个空位时端口路径借出失败**，按节点借出能成功；**借出失败后 netlink 事件源不撤销**，DM 随即退出，无害。两条都见[端口路径报告](2026-12-14-usb-pt-port.md)的复审 nit。
- **读不出端口的节点不查重复**：sysfs 链接读不到时端口名为空，这样的节点可以和别的借出重复。
