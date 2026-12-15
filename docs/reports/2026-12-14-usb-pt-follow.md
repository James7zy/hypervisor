# 按节点借出的 USB 设备换个口插回也借回：切片报告

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）[身份报告](2026-12-14-usb-pt-ident.md)留下的缺口：“插回到别的物理端口”。设计见 [spec](../superpowers/specs/2026-12-14-usb-pt-follow.md)。

## 为什么要做

- 身份检查之后，按节点借出（`--vusb-pt /dev/bus/usb/BBB/DDD`）的意思是“借这一个设备”：只有身份相同的设备才借回。
- 但 DM 只盯着设备原来的端口路径。用户把 U 盘换一个物理口插回，它就留在 Service VM，VM2 再也拿不回。
- 按端口路径借出（`--vusb-pt 2-1`）借的是端口，不跟设备走，本片不改。

## 改了什么

| commit | 内容 |
|---|---|
| `328e8fd2` | `usb_pt.c`：`pt_back` 多一个新端口参数，换口时读新端口的身份和速度，借回后改端口；`is_product` 预筛；`pt_port_lent` 把已拔出的设备也算作占着端口；`pt_uevents` 的匹配条件；头注释。1 个文件，+66/-26。 |
| `1658e749` | host 测试：xhci_test 1149 条断言（上一片 1064）。Linux gate 场景 6 加“按节点借出，换到 QEMU 4 号口插回”一段，第一块盘改用显式 serial `hyper-usb-one`。两份 gate initramfs 重新 pin。5 个文件，+344/-16。 |

### 设计

- **哪些 uevent 会去试**：`pt_uevents` 对每个已拔出的设备：
    - 端口路径与它的端口相同：照旧 `pt_back`（按端口路径借出的设备只走这一条）；
    - 按节点借出（`ided`）、DEVPATH 最后一段是合法端口路径（根集线器 `usb2` 不算）、uevent 的 `PRODUCT` 与记下的 idVendor/idProduct/bcdDevice 相同、新端口没有被别的借出设备占着（`pt_port_lent`）：作为换口候选 `pt_back`。
- **PRODUCT 预筛**（`is_product`）：usbcore 的 usb_device uevent 带 `PRODUCT=%x/%x/%x`（`drivers/usb/core/driver.c` `usb_dev_uevent`）。按身份的前 6 个字节拼出同样格式的字符串比较。目的是不打开无关设备：usbfs 的 `open` 要拿设备锁，usbcore 在接口 probe 期间一直持有，还会 autoresume 设备，打开一个慢设备会卡住 DM 主循环。通过预筛的设备在 `open` 时仍可能等它自己的锁。
- **换口时 `pt_back` 的检查**，依次：
    - 打开新节点失败：不打印（同端口时照旧打印到 stderr）；
    - `pt_id(fd, 新端口)` 读身份，serial 从新端口读；不同就关掉，不打印（同端口时照旧打印拒绝行）；
    - 速度类别：读 `/sys/bus/usb/devices/<新端口>/speed`（已有的 `sys_num`），≥5000 算 SuperSpeed，和借出时的 `p->u.speed` 是否 SuperSpeed 比较。不同或读不到：关掉，打印 `dm: usb-pt <旧端口> back on <新端口> at another speed, not lent`，不发 usbfs 请求。虚拟端口按速度组分配，换了速度类别的设备挂不上原来的端口。
- **借回之后**：`pt_take`、换 fd 都成功后才打印 `dm: usb-pt <旧端口> now on <新端口>`，把 `p->port` 改成新端口，再打印 `back on`。之后的拔出、插回、日志、`pt_port_lent` 都按新端口。借出失败不打印，端口不改，由随后的 `bind` 再试。
- **`pt_port_lent`**：条件从 `!p->released` 改为 `p->gone || !p->released`。已拔出的设备回来失败时交还了接口（`released` 为 1），但仍在等这个端口；不算它的话，同一次 uevent 里换口的设备会先借到这个端口，原来的设备再走同端口分支，把同一个设备借两次。
- **`pt_back` 的 `shortcut:`**（“控制器拒绝时设备留在手里却不在端口上”）删掉：它的前提“同一 sysfs 端口，所以同一根集线器、同一速度类别”现在由速度检查保证，换成一句普通注释。
- **`is_product` 的字节序**：用 `d[0] | d[1] << 8` 从身份缓冲区拼出 16 位值。缓冲区是 `pread` 从 usbfs 读出的设备描述符，但 usbfs 不给原始字节：`usbdev_read` 复制时先对 bcdUSB、idVendor、idProduct、bcdDevice 做 `le16_to_cpus`（`drivers/usb/core/devio.c`），这几个字段是主机字节序。所以现写法只在小端主机上对；本工程构建的目标（arm64、x86）都是小端，保留现写法。大端主机上要改成 `memcpy` 到 `uint16_t`。

```mermaid
sequenceDiagram
    participant K as Service VM 内核
    participant P as usb_pt
    participant X as xHCI（VM2）
    K->>P: 设备从 2-2 拔出（usbfs ENODEV）
    P->>X: detach，VM2 端口清空
    K->>P: usb_device add（2-4，PRODUCT 相同）
    P->>P: pt_port_lent(2-4) 为假，pt_back
    P->>P: pt_id 读新端口 serial，身份相同
    P->>P: 读 2-4/speed，速度类别相同
    P->>P: pt_take，换 fd
    P->>P: 打印 now on 2-4，端口改为 2-4
    P->>X: attach，VM2 原端口重新枚举
    K->>P: 别的设备 add（PRODUCT 不同）
    Note over P: 不打开，不打印
```

## 验证

- **host 测试**：`xhci_test` 1149 条断言，ASan/UBSan 构建（`ASAN_OPTIONS=detect_leaks=0`）同样全过；`make host-test`、`make dm`、`make dm-x86`、`run_linux_xvm_test.py --self-test` 通过。新用例 `pt_follow`：
    - 按节点借出（2-3.4，带 serial），拔出；之后 2-3.4 的 serial 文件随设备消失；
    - 根集线器的 add：不打开；
    - 2-4 上 idVendor 不同的设备（`PRODUCT` 不同）：不打开；同 PRODUCT、serial 不同的设备：打开一次、关掉（fd 编号不涨），usbfs 没有调用，不打印；
    - 它自己出现在高速口 1-3：不借，usbfs 没有调用，打印 `at another speed` 一行；
    - 它自己出现在 2-4：add 时拿接口失败，不打印；bind 时借回，打印 `now on 2-4` 和 `back on`；之后按端口路径借 `2-4` 被拒（`EBUSY`）；再拔出、插回 2-4 照常；
    - v 按端口路径借 2-4（空着），x 按节点借 2-3.4 并拔出，x 出现在 2-4：add 时 v 回来失败，bind 时 v 借回，x 两次都不借；x 回到 2-3.4 照常借回；
    - 按端口路径借出 2-3.4、拔出：2-4 上的设备不打开，回到 2-3.4 照常。
    - 假 uevent 的 `PRODUCT` 由测试设定；pt_replug 用例与 develop 相同（无关端口不打开）。
- **RED**：RED 提交 `4dcaad8f` 的测试编到 develop `63b9e3c1` 的 `usb_pt.c` 上：

```
FAIL tests/host/xhci_test.c:2132: not_back(w, opens + 1)
FAIL tests/host/xhci_test.c:2134: not_back(w, opens + 2)
FAIL tests/host/xhci_test.c:2166: out_is(f, out, gone)
FAIL tests/host/xhci_test.c:2411: pt_nclaim == 0 && pt_nlog == 0 && pt_nadd == nadd && not_back(w, opens + 1)
FAIL tests/host/xhci_test.c:2414: out_is(f, out, "")
FAIL tests/host/xhci_test.c:2430: out_is(f, out, "dm: usb-pt 2-3.4 back on 1-3 at another speed, not lent\n")
FAIL tests/host/xhci_test.c:2034: pt_nadd == nadd && pt_on == 1 && fstat(pt_watched, &st) == 0 && st.st_ino == pt_ino
FAIL tests/host/xhci_test.c:2036: w->ops->request(w, get_dev_desc, b, 8) == 8 && pt_nctrl == k + 1 && pt_ctrl.wValue == 0x100
FAIL tests/host/xhci_test.c:2037: w->ops->data(w, 0x81, b, 8) == -EAGAIN && pt_nsubmit == sub + 1 && pt_nfly == 1
FAIL tests/host/xhci_test.c:1401: 0
FAIL tests/host/xhci_test.c:2040: w->ops->data(w, 0x81, b, 8) == 2 && memcmp(b, "ok", 2) == 0
FAIL tests/host/xhci_test.c:2448: out_is(f, out, "dm: usb-pt 2-3.4 now on 2-4\ndm: usb-pt 2-4 back on /dev/bus/usb/002/006\n")
FAIL tests/host/xhci_test.c:2034: pt_nadd == nadd && pt_on == 1 && fstat(pt_watched, &st) == 0 && st.st_ino == pt_ino
FAIL tests/host/xhci_test.c:2036: w->ops->request(w, get_dev_desc, b, 8) == 8 && pt_nctrl == k + 1 && pt_ctrl.wValue == 0x100
FAIL tests/host/xhci_test.c:2037: w->ops->data(w, 0x81, b, 8) == -EAGAIN && pt_nsubmit == sub + 1 && pt_nfly == 1
FAIL tests/host/xhci_test.c:1401: 0
FAIL tests/host/xhci_test.c:2040: w->ops->data(w, 0x81, b, 8) == 2 && memcmp(b, "ok", 2) == 0
FAIL tests/host/xhci_test.c:2466: out_is(f, out, "dm: usb-pt 2-4 gone\ndm: usb-pt 2-4 back on /dev/bus/usb/002/007\n")
FAIL tests/host/xhci_test.c:2467: detached == 2
FAIL tests/host/xhci_test.c:2470: pt_nlog == 4 && log_is(both, 4, 0)
FAIL tests/host/xhci_test.c:2480: x != NULL && v != NULL && v->absent
FAIL tests/host/xhci_test.c:2820: a != NULL && b != NULL
xhci FAIL (1003 assertions)
```

  - 2132、2134：RED 当时要求按节点借出的设备打开其他端口的节点（审查后改为 PRODUCT 预筛，这两条恢复为 develop 的“不打开”）；
  - 2411、2414：另一个端口上的设备没有被打开；2430：速度不同时没有说明行；2448：没有换口借回；
  - 其余是连带失败：设备没有借回，之后的回收、再拔出、第二组设备都对不上。
- **变异**：审查者提出的 4 个变异全部被测试抓到（每个先 `sed` 改一份 `usb_pt.c`，再和测试一起编译运行）：

| 变异 | 第一条失败 |
|---|---|
| `pt_id(fd, p->port, id)`（读旧端口的 serial） | `xhci_test.c:2439` `at another speed` 那一行对不上 |
| 换口分支去掉 `!pt_port_lent(port)` | `xhci_test.c:2514` `attached == 0 && pt_nclaim == 1` |
| 去掉 `is_product` 预筛 | `xhci_test.c:2134` `not_back(w, opens)` |
| `pt_port_lent` 恢复为 `!p->released` | `xhci_test.c:2517` `attached == 1 && attached_dev == v && pt_nclaim == 2` |

- **Linux gate 场景 6**：身份那一段之后，第一块盘按节点借出、拔出，用 QMP `device_add` 插到 QEMU 4 号口（Service VM 的另一个 SuperSpeed 口），serial 仍是 `hyper-usb-one`：DM 打印 `now on`，VM2 在原来的端口上重新枚举、读出两段内容；DM 退出码 0，Service VM 的键盘仍在 usbhid 上。
    - 第一块盘的显式 serial：见下面关卡②第一次失败。
- **x86**：没有 USB 直通场景；DM 在 x86 上只编译、换进 gate 镜像，`test-x86-dm` 覆盖。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `98897669` → `5c3b27e5` | `/hyper-dm` `c0365762` |
| x86 | `9a454254` → `a9224bbb` | `bin/hyper-dm` `8dabcf7e` |

- develop 的旧镜像留作 `*.pre-followdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。
- 审查之前的候选 `dda5275a` 用过中间镜像 arm64 `9fbac0a0`、x86 `2a96c745`（DM `50843ecb` / `2de39704`）；审查修正改了 DM，镜像从这对中间镜像再换一次，备份仍是 develop 的原镜像。
- 从镜像里取回 DM，确认与构建产物逐字节相同。

### 关卡② 证据

日志在 `hv-artifacts/rk3588-gates/ptfollow/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`）。

- **候选 `dda5275a`**（审查修正之前），21:14 起跑，test-linux rc=2（266 s），之后各项停跑。场景 6 身份那一段通过，换口那一段在 DM 起作用之前就失败了：

```
Traceback (most recent call last):
  File "/hv/wt/wt-ptfollow-gate.s0/tests/run_linux_xvm_test.py", line 2690, in <module>
    run(args.log)
  File "/hv/wt/wt-ptfollow-gate.s0/tests/run_linux_xvm_test.py", line 2083, in run
    qmp6.call("device_add", {"driver": "usb-storage", "bus": "usb-bus.0", "port": "4",
  File "/hv/wt/wt-ptfollow-gate.s0/tests/run_pause_confirm.py", line 79, in call
    raise RuntimeError(rep["error"])
RuntimeError: {'class': 'GenericError', 'desc': "The serial number can't be longer than 20 characters when it is also used as the default for device_id"}
make: *** [Makefile:2371: test-linux] Error 1
```

  - 原因：gate 从 Service VM 的 sysfs 读出第一块盘的 serial，再在 `device_add` 里显式给出。这个 serial 是 QEMU 按端口路径生成的默认值（`hw/usb/desc.c` `usb_desc_create_serial`），超过 20 个字符。usb-storage 把显式 serial 交给内部创建的 scsi-hd（`scsi_bus_legacy_add_drive`），scsi-disk 在没有 `device_id` 时用 serial 作默认 `device_id`，超过 20 个字符就拒绝（`hw/scsi/scsi-disk.c`，`MAX_SERIAL_LEN_FOR_DEVID`）。usb-storage 没有 `device_id` 属性可单独设置；`-global scsi-hd.device_id` 会作用到所有盘，不用。
  - 修正：第一块盘从一开始就用显式短 serial `hyper-usb-one`（Makefile 的 `-device`，以及 usbstick2 到 usbstick5 每次 `device_add`），和第二块盘 `hyper-usb-two` 写法一样；身份一段的语义不变。
- **候选 `1658e749`**（审查修正和 serial 修正之后），21:24 到 21:50，8 项全部 rc=0，镜像校验每次都通过：
    - test-linux（345 s，`linux.log`），场景 6 有下面这一行；
    - host-test（35 s，xhci 1149 条断言）；
    - test（ALL PASS，806 s）；
    - test-x86（svm，109 s）和 vmx 下的 test-x86（112 s）；
    - rk3588 build（5 s）；
    - svm 和 vmx 下各一次 `test-x86-dm`（99 s、48 s）。

场景 6 换口那一段的输出：

```
VM2 with the USB disk lent by its node /dev/bus/usb/002/007: unplugged from 2-2 and plugged in on 2-4 (QMP device_add port 4, its serial kept): the DM lent it from there ('dm: usb-pt 2-2 now on 2-4'), VM2 enumerated it anew on its same port and read both patterns; powered off, the Service VM's keyboard still on usbhid
```

## 独立审查

第一轮：PASS，带 3 条 minor，全部采纳。

| # | 意见 | 处理 |
|---|---|---|
| 1 | 回来失败的已拔出设备 `released` 为 1 但仍占着端口，换口的设备可以借到它上面，同一次 uevent 的同端口分支再 claim 同一个设备（借两次） | `pt_port_lent` 改为 `(p->gone || !p->released)`；host 测试加“v 回来失败后 x 仍不借”的一段，去掉修正就失败 |
| 2 | 变异 `pt_id(fd, p->port, id)` 能通过：假 sysfs 给 2-3.4 和 2-4 同一个 serial | 设备拔出后 2-3.4 的 serial 文件消失（`pt_serial34_gone`） |
| 3 | 有按节点借出的设备拔出期间，每个新设备的 add/bind 都打开节点；usbfs `open` 等设备锁、autoresume，会卡住 DM 主循环 | 换口候选先比较 uevent 的 `PRODUCT`，不同不打开；pt_replug 恢复为 develop 的“不打开”；注释说明通过预筛的设备仍可能等锁 |

- 第二轮：PASS。一条 nit 接受、不改：`is_product` 用 `d[0] | d[1] << 8` 拼 16 位值，而 usbfs 给出的这几个字段是主机字节序，只在小端主机上对；所有构建目标都是小端，不改，大端主机上要改成 `memcpy` 到 `uint16_t`（见设计一节）。
- 三条修正和 gate serial 修正都 amend 进原来的两个提交（feat `ee0352f4` → `328e8fd2`，test `dda5275a` → `1658e749`），保持 feat 在 test 之前、各一个提交。

## 流程

- **新的 subagent 分派 2 次**：RED、GREEN。
- **续派**：审查两轮、关卡②门禁续派；GREEN 的开发者续派做审查修正、gate serial 修正、两次镜像换装与 pin，以及本文档。

## 墙钟

- 约 55 分钟，21:01 到约 21:56：
    - 21:01 建分支，21:08 RED 提交；
    - 21:11 GREEN 提交，21:13 换镜像、重新 pin（`dda5275a`），21:14 起跑关卡②，同时审查；
    - 21:18 test-linux 在换口那一段失败（QEMU 拒绝 serial）；
    - 21:21 到 21:23 审查修正和 serial 修正（`328e8fd2` / `1658e749`），镜像再换一次；
    - 关卡② 21:24 到 21:50；
    - 本文档约 21:56。

## 已知缺口

- **身份可以被冒充**（按设计）：抄了 idVendor、idProduct、bcdDevice 和 serial 的设备会被当成原设备借出，换口后同样如此。
- **插回时 DM 主循环可能阻塞**：等 Service VM 的 generic driver probe 完成；换口时只对 `PRODUCT` 相同的设备如此。
- ~~**SIGKILL 或崩溃时不交还接口**：同[归还报告](2026-12-14-usb-pt-rebind.md)。~~ 已解决，见 [keeper 报告](2026-12-14-usb-pt-keeper.md)。
- **多接口设备的交还**：只在假 usbfs 上测过，gate 的 U 盘只有一个接口。
- **按端口路径借出的设备不跟着走**（按设计）：只看自己的端口。
- **同一身份的多个副本**：拔出期间同时出现，取第一个被 uevent 报上来的。
- **拒绝行按 uevent 打印**：一次真实插入可能打印两次（`add`、`bind`），`at another speed` 那一行也是。
