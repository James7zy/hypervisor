# USB 直通：按端口路径借出，DM 启动时设备可以不在

> 日期：2026-12-14。Jira HV-66（重开）。[插回报告](../../reports/2026-12-14-usb-pt-replug.md) 剩余缺口之一：“借出 DM 启动时不存在的设备”。时间盒约 3 小时。

## 背景

- 现在 `--vusb-pt /dev/bus/usb/BBB/DDD` 只能借出 DM 启动时已经插着的设备；设备号每次插拔都会变，用户得先查出当前节点。
- ACRN 按物理端口映射（`--s xhci,1-2`，`pci_xhci_parse_bus_port` 和 `native_ports[]`）：端口上什么时候插上设备都能接上，启动时可以是空的。
- 插回片已经有了按端口路径（sysfs 名，如 `2-1`）匹配 uevent、重新拿下接口、通过 `attach` 钩子接回 xHCI 的整条路径。缺的只是“一开始就不在”。

## 设计

- **参数**：`--vusb-pt` 同时接受两种写法，含 `/` 的是 usbfs 节点（照旧），否则是端口路径（`B-P[.P…]`，每段是从 1 起、无前导零的十进制数，总长小于 32 字节）。
- **端口路径、设备在**：从 `/sys/bus/usb/devices/<端口路径>/busnum`、`devnum` 得到节点，按原流程借出。
- **端口路径、设备不在**：
    - usb_pt 建一个“消失”状态的设备：没有 fd（`-1`），端口路径已知，开始监听 uevent（`pt_listen`）；
    - 速度按根集线器判断：`/sys/bus/usb/devices/usb<B>/speed` ≥ 5000 是 SuperSpeed（接 xHCI 3、4 号端口），否则是高速（1、2 号端口）；
    - 交给 xHCI 时端口是空的，但记下这个设备要接的端口（与 `xhci_detach` 留下的 `left[p]` 是同一种记录），设备插上后走现有的 `attach` 钩子接上。
    - 推荐做法：`struct usb_dev` 加一个由设备设置的 `absent` 标志，`xhci_attach` 看到它就只记 `left[p] = u`，PORTSC 保持空端口（不置 CSC）。实现者可以换更小的做法，在报告里说明。
- **插上之后**：`pt_back` 原来用 `dup3` 换到旧 fd 号；旧 fd 是 `-1` 时，直接用新 fd，并第一次登记 fd 事件源（`dm_add_fd_ev`），占用的就是原本给 usbfs 文件留的那个槽位，`DM_FD_SOURCES` 不变。
- **退出时归还**：从未插上的设备没有 fd，跳过。
- **日志**：设备不在时打印 `dm: vm2 usb <端口路径> on port N, absent`，插上后照现有的 `back on` 一行。

## 不做

- 同一个端口路径上插了另一种设备时的身份检查（与 ACRN 一致，插上什么借出什么）。
- 多个 `--vusb-pt`。

## 验收

1. **host 测试**：
    - 参数：端口路径的合法性检查（拒绝 `../`、空串、非数字）。
    - 设备在：经 sysfs 假数据找到节点并借出，与按节点借出的结果相同。
    - 设备不在：xHCI 端口为空、无事件；匹配的 uevent 到来后端口连上，发一个 Port Status Change Event，之后能照常枚举。
    - 退出归还：从未插上的设备没有任何 ioctl。
2. **Linux gate**（场景 6 之后，或新开一段）：
    - 用端口路径借出（覆盖“设备在”）；
    - 先 `device_del` 让端口空着，再用端口路径启动 DM，VM2 起来后 `blockdev-add` 和 `device_add` 插上 U 盘：VM2 识别出设备、读到内容，DM 日志里有 absent 和 back on 两行。
3. **全量门禁**：逐项单独跑，日志放进本片自己的目录；另加 `test-x86-dm`（svm、vmx）；两份 gate 镜像换 DM 并重新 pin。

## RED 之后补定（2026-12-14）

- **参数分流**：含 `/` 的参数一律按 usbfs 节点处理，所以 `../x`、`2-1/..` 走节点路径，打开失败后返回 NULL，不碰 sysfs。原文“拒绝 `../`”由这条规则自然满足。
- **端口路径格式**：数字、一个 `-`、数字，后面可以跟若干个 `.数字`，总长小于 32 字节；不合格时返回 EINVAL，并且不读 sysfs。
- **bus 不存在**（读不到 `usb<B>/speed`）：返回 NULL，errno 取读 sysfs 时的错误（通常是 ENOENT）。
- **sysfs 的读法**：用 `open` 和 `read`（host 测试只伪造了 `open`）。
- **设备不在时的输出**：`usb_pt_new` 不打印；`main.c` 打印 `dm: vm%ld usb %s on port %d, absent`。
- **接口**：
    - `struct usb_dev` 加 `int absent;`，由设备设置；
    - `xhci_attach` 遇到 absent 设备只记 `left[p]`，端口保持 PP|RxDetect，不置 CSC，不发事件；
    - `pt_back` 遇到旧 fd 为 -1 时，直接用新 fd，第一次 `dm_add_fd_ev(fd, POLLOUT, pt_reap, p)`；之后再插回时照旧 `dup3`。
- **gate**：场景 6 改成按端口路径借出；之后新加一段“端口空着时启动 DM”。`usbdisk2` 留在 QEMU 里不删。Makefile 里描述 U 盘的注释由实现者顺手更新。

## 审查后补定（2026-12-14）

独立审查 PASS，带 minor；按审查意见改了实现，结果见[报告](../../reports/2026-12-14-usb-pt-port.md)。与上文不同之处：

- **先监听，再读 busnum**：按端口路径借出时，在读 `busnum` 之前打开 uevent socket（`pt_listen`），读完之后才插上的设备也能被听到。
- **没有监听就不借出不在的设备**：socket 打不开时，设备不在的情况返回 NULL，errno 取打开 socket 时的错误；设备在的情况照常借出，只是插回不会生效（与按节点借出相同）。`pt_listen` 失败后下次调用会重试。
- **`left[]` 也算占用**：`xhci_attach` 遇到 `dev_at` 或 `left[]` 已被占的端口返回 `-EBUSY`；`left[p] == u`（设备回到自己离开的端口）除外。
- **端口路径的数字**：每段从 1 起、不能有前导零（`2-03`、`02-3`、`2-0` 返回 EINVAL），与 sysfs 的写法一致。
