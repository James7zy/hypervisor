# 按节点借出的 USB 设备只借回它自己：切片报告

> 日期：2026-12-14。USB 直通（Jira HV-66，重开）从[插回报告](2026-12-14-usb-pt-replug.md)起一直留着的缺口：“插回的设备不做身份检查”。设计见 [spec](../superpowers/specs/2026-12-14-usb-pt-ident.md)。

## 为什么要做

- 插回片之后，借出的设备一拔掉，DM 就盯着它原来的端口路径。这个端口上之后出现的 usb_device 不管是什么，都会借给 VM2。
- 两种借法本来意思不同：
    - `--vusb-pt /dev/bus/usb/BBB/DDD`（按节点）借的是**这一个设备**；
    - `--vusb-pt 2-1`（按端口路径）借的是**这个端口**，插什么借什么，和 ACRN 按物理端口映射一致。
- 按节点借出时，拔掉后在同一端口插上别的设备（例如用户自己的键盘），这个设备也会被 VM2 拿走，Service VM 就失去了它。

## 改了什么

| commit | 内容 |
|---|---|
| `c209f2ae` | `usb_pt.c`：`pt_id`、`PT_ID_LEN`，按节点借出时记下身份，`pt_back` 比较身份，头注释。1 个文件，+52/-6。 |
| `12d50f3f` | host 测试：xhci_test 1064 条断言。Linux gate 场景 6 加“按节点借出，换一块盘插回被拒”一段。两份 gate initramfs 重新 pin。5 个文件，+231/-18。 |

### 设计

- **身份**：设备描述符的 idVendor、idProduct、bcdDevice（第 8–13 字节），加上端口 sysfs 的 `serial`。缓冲区 `id[PT_ID_LEN]`（`6 + 64`）放在 `struct usb_pt` 里，`ided` 标记是否要比较。
- **`pt_id(fd, port, id)`**：
    - 先清零缓冲区，再用 `pread(fd, id, 6, 8)` 读设备描述符。usbfs 的 `read` 从文件位置开始读，读完会推进位置；`pt_take` 接着用 `read` 从头读描述符，所以这里必须用 `pread`，不动文件位置。
    - 再 `open` + `read` 读 `/sys/bus/usb/devices/<端口路径>/serial` 的原始内容（含结尾换行），最多 `PT_ID_LEN - 7` 字节，留一个结尾的 0。文件不存在算空串；更长的 serial 截断，两次读法相同，比较仍然有效。
- **记下身份**：`usb_pt_new` 按节点借出、`pt_find_port` 查出了端口、重复借出检查之后，在 `pt_take` 之前调 `pt_id`；失败就不借。读不出端口的节点不记身份，它本来就不会被插回。
- **比较身份**：`pt_back` 打开新的 usbfs 文件后，在 `pt_take` 之前读新设备的身份，和记下的逐字节比较。读不出或者不同时：关掉新文件，不发 ioctl、不 claim、不交还、不加 DM 事件源、不 attach，设备仍是 gone，继续等原来的设备；stdout 打印 `dm: usb-pt <端口路径> back as another device, not lent`。
- **拒绝的那一行可能打印两次**：真实插入时内核对同一个设备发 `add` 和 `bind` 两个 uevent，每个都会走到 `pt_back`。接受，不另加去重状态。
- **按端口路径借出**：不记身份，不比较，插回什么借什么，行为不变。
- usb_pt 头注释：说明按节点借出只借回它自己、按端口路径借出插什么借什么（ACRN 的端口映射）；原来 `ponytail:` 里“不做身份检查”删掉，新加一条 `ponytail:`，说明身份是设备自己报告的，防不了冒充。

```mermaid
sequenceDiagram
    participant K as Service VM 内核
    participant P as usb_pt
    participant X as xHCI（VM2）
    K->>P: 原设备拔出（usbfs ENODEV）
    P->>X: detach，端口清空
    K->>P: 另一个设备 add uevent（同一端口）
    P->>P: pt_back：打开新 usbfs 文件
    P->>P: pt_id：身份不同
    P->>P: close，打印 back as another device, not lent
    Note over P,X: 设备留在 Service VM，VM2 端口仍空
    K->>P: 原设备 add uevent
    P->>P: pt_back：pt_id 相同，pt_take
    P->>X: attach，VM2 重新枚举
```

## 验证

- **host 测试**：`xhci_test` 1064 条断言（上一片 996 条），ASan/UBSan 构建（`ASAN_OPTIONS=detect_leaks=0`）同样全过。新用例 `pt_ident`：
    - 按节点借出（带 serial），拔出；
    - 同一端口插回 idVendor、idProduct、bcdDevice 各改一个字节的设备、serial 不同的设备、没有 serial 的设备，都被拒：新文件已关（fd 编号不涨），usbfs 没有调用，没有 claim，没有新事件源，没有 attach，stdout 恰好一行拒绝；设备仍是 gone，netlink 仍在监听；
    - 原设备插回：照常借回，退出时交还；
    - 按端口路径借出：换了设备插回照常借回。
    - 假 sysfs 加上端口的 `serial`；“另一个设备”的 usbfs 文件是同一份描述符改一个字节。
- **RED**：RED 提交的测试编到 develop `1261c70b` 的 `usb_pt.c` 上（只测试变，DM 不变）：

```
FAIL tests/host/xhci_test.c:2267: pt_nclaim == 0 && pt_nlog == 0 && pt_nadd == nadd && not_back(w, opens + 1)
FAIL tests/host/xhci_test.c:2268: out_is(f, out, "dm: usb-pt 2-3.4 back as another device, not lent\n")
FAIL tests/host/xhci_test.c:2268: out_is(f, out, "dm: usb-pt 2-3.4 back as another device, not lent\n")
FAIL tests/host/xhci_test.c:2268: out_is(f, out, "dm: usb-pt 2-3.4 back as another device, not lent\n")
FAIL tests/host/xhci_test.c:2268: out_is(f, out, "dm: usb-pt 2-3.4 back as another device, not lent\n")
FAIL tests/host/xhci_test.c:2268: out_is(f, out, "dm: usb-pt 2-3.4 back as another device, not lent\n")
FAIL tests/host/xhci_test.c:2025: pt_nadd == nadd && pt_on == 1 && fstat(pt_watched, &st) == 0 && st.st_ino == pt_ino
FAIL tests/host/xhci_test.c:2027: w->ops->request(w, get_dev_desc, b, 8) == 8 && pt_nctrl == k + 1 && pt_ctrl.wValue == 0x100
FAIL tests/host/xhci_test.c:2028: w->ops->data(w, 0x81, b, 8) == -EAGAIN && pt_nsubmit == sub + 1 && pt_nfly == 1
FAIL tests/host/xhci_test.c:1395: 0
FAIL tests/host/xhci_test.c:2031: w->ops->data(w, 0x81, b, 8) == 2 && memcmp(b, "ok", 2) == 0
FAIL tests/host/xhci_test.c:2279: out_is(f, out, "dm: usb-pt 2-3.4 back on /dev/bus/usb/002/004\n")
FAIL tests/host/xhci_test.c:2282: pt_nlog == 4
xhci FAIL (1065 assertions)
```

  前 6 行是拒绝本身：旧代码把第一个“另一个设备”借了出去（2267 行），之后每次都没有拒绝的那一行。后面几行是连带失败：原设备回来时，设备已经被别的设备借走，不再是 gone。
- **变异**：审查者对实现做了 6 个变异，全部被测试抓到。
- **Linux gate 场景 6**：两个盘同时借出那一段之后，第二块盘离开端口（`device_del usbstickb`，等它的 sysfs 目录消失）。第一块盘按节点借出、拔出，第二块盘插到同一个 QEMU 端口 2（同一端口路径，serial 不同）：DM 打印拒绝的那一行，VM2 没有出现新设备，Service VM 里第二块盘枚举出来、接口没有被 usbfs 认领。再拔掉它、插回第一块盘：DM 借回，VM2 重新枚举并读出两段内容。DM 退出码 0，Service VM 的键盘仍在 usbhid 上。
    - spec 原来要验“第二块盘被 Service VM 的 usb-storage 绑定”，但 Service VM 的镜像里没有 usb-storage 模块（只在 VM2 的 initrd 里），RED 之后补定改为“枚举出来，接口没有被 usbfs 认领”，同样证明 DM 没有拿走它。
- **x86**：没有 USB 直通场景；DM 在 x86 上只编译、换进 gate 镜像，`test-x86-dm` 通过。

### gate 镜像

| 架构 | initramfs | 变化 |
|---|---|---|
| arm64 | `da35e56c` → `98897669` | `/hyper-dm` `b3d9f89c` |
| x86 | `79bcf729` → `9a454254` | `bin/hyper-dm` `27a4fa5a` |

- develop 的旧镜像留作 `*.pre-identdm`（本机 `hv-artifacts/archive/linux-gate-backup/`，D 上 `images/{arm64,x86}/`）。
- 从镜像里取回 DM，确认与构建产物逐字节相同。审查修正之后重新构建的 DM 也与镜像里的逐字节相同（DM 不带 `-g`，源码不用 `__LINE__`，注释和宏只改文本），镜像没有再换。

### 关卡② 证据

日志在 `hv-artifacts/rk3588-gates/ptident/`（`sum`、各项 `*.log`，镜像校验在 `pins.log`：除 host-test 和 rk3588 build 外，每项之前都校验通过）。

- **候选 `418a0dbb`**（审查修正之前），20:26 到 20:52，8 项全部 rc=0：
    - test-linux（356 s，`linux.log.418a0dbb`），场景 6 有下面这一行；
    - host-test（34 s，xhci 1064 条断言）；
    - test（ALL PASS，807 s）；
    - test-x86（svm，110 s）和 vmx 下的 test-x86（112 s）；
    - rk3588 build（5 s）；
    - svm 和 vmx 下各一次 `test-x86-dm`（100 s、60 s）。
- **候选 `12d50f3f`**（审查修正之后），20:52 到 20:58，只跑 test-linux 和 host-test，都是 rc=0：
    - test-linux（336 s，`linux.log`），场景 6 有同样的一行；
    - host-test（8 s，xhci 1064 条断言）。

场景 6 身份那一段的输出（两个候选相同）：

```
VM2 with the USB disk lent by its node /dev/bus/usb/002/005: unplugged, the second disk (serial hyper-usb-two) plugged in on its port 2-2 was refused by the DM ('dm: usb-pt 2-2 back as another device, not lent'), VM2's port stayed empty and the Service VM kept it unclaimed; the first disk plugged in again was lent, VM2 enumerated it and read both patterns; powered off, the Service VM's keyboard still on usbhid
```

## 独立审查：PASS，带 minor

| # | 意见 | 处理 |
|---|---|---|
| 1 | 身份是设备自己报告的，防不了冒充，头注释没写 | `usb_pt.c` 头注释加一条 `ponytail:` |
| 2 | gate 里 `device_del usbstickb` 之后没等它离开就查第一块盘的节点 | 等 `/sys/bus/usb/devices/<port8>` 消失，和空端口那一步等法相同 |
| 3 | 身份长度 `6 + 64`、`63` 是散落的字面量 | `#define PT_ID_LEN (6 + 64)`，三处都用它 |
| 4 | `xhci_test.c` 头注释有一行超长 | 重排到 72 列 |

- 四条都 amend 进原来的两个提交（feat `702a9461` → `c209f2ae`，test `418a0dbb` → `12d50f3f`），test 提交的说明（含重新 pin 的那段）不变。
- 修正后 DM 与镜像里的逐字节相同，镜像不换；`418a0dbb` 跑完整套门禁，`12d50f3f` 只重跑 test-linux 和 host-test（改动在 gate 脚本和测试注释）。

## 流程

- **新的 subagent 分派 2 次**：RED、GREEN。
- **续派**：审查和关卡②门禁续派；GREEN 的开发者续派做镜像换装与 pin、审查修正和本文档。

## 墙钟

- 约 50 分钟，20:12 到约 21:02：
    - 20:12 建分支，20:20 RED 提交和 spec 补定；
    - 20:23 GREEN 提交，20:25 换镜像、重新 pin（`418a0dbb`），20:26 起跑关卡②，同时审查；
    - 20:29 审查修正（`c209f2ae` / `12d50f3f`），DM 不变，镜像不换；
    - 关卡② 20:26 到 20:58；
    - 本文档约 21:02。

## 已知缺口

- **身份可以被冒充**（按设计）：抄了 idVendor、idProduct、bcdDevice 和 serial 的设备会被当成原设备借出。
- ~~**插回到别的物理端口**：不会借出。~~ 已解决（按节点借出；按端口路径借出仍只看自己的端口），见[换口报告](2026-12-14-usb-pt-follow.md)。
- **插回时 DM 主循环可能阻塞**：等 Service VM 的 generic driver probe 完成。
- **SIGKILL 或崩溃时不交还接口**：同[归还报告](2026-12-14-usb-pt-rebind.md)。
- **多接口设备的交还**：只在假 usbfs 上测过，gate 的 U 盘只有一个接口。
- **拒绝的那一行按 uevent 打印**：一次真实插入可能打印两次（`add`、`bind`）。
- **“留在 Service VM”在 gate 里验成“枚举出来、没有被认领”**：gate 的 Service VM 没有 usb-storage。
