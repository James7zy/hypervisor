# USB 直通：按节点借出的设备，换个口插回也借回

> 日期：2026-12-14。Jira HV-66（重开）。[身份检查报告](../../reports/2026-12-14-usb-pt-ident.md) 剩余缺口之一：“设备从另一个端口回来”。时间盒约 3 小时。

## 背景

- 身份检查之后，按节点借出（`--vusb-pt /dev/bus/usb/BBB/DDD`）的意思是“借这一个设备”：只有身份相同的设备才会被借回。
- 但 DM 只盯着设备原来的端口路径。用户把 U 盘换一个物理口插回，它就留在 Service VM，VM2 再也拿不回。
- 按端口路径借出（`--vusb-pt 2-1`）的意思是“借这个端口”，不跟设备走，本片不改。

## 设计

- **匹配**：对已拔出、记下了身份（`ided`）的设备，`pt_uevents` 不再要求端口路径相同。任何 usb_device 的 add/bind uevent 都打开它的节点、读身份；身份相同就借回。
    - 端口路径匹配的设备（按端口路径借出，或身份相同且端口也相同）照旧。
    - 新端口已经被另一个借出的设备占用（`pt_port_lent`）时不借。
- **借回后**：`p->port` 改成新的端口路径，之后的拔出、插回、日志、`pt_port_lent` 都按新端口；VM2 看到的虚拟端口不变。
- **速度**：新端口的速度类别（SuperSpeed 还是高速及以下）与借出时不同（例如 USB 3 的盘插进 USB 2 的口），虚拟端口接不了它，就不借，打印一行说明，设备留在 Service VM。这同时关掉 `pt_back` 里“速度不同会留在手里却不在端口上”的那个 `shortcut:` 的前提（改写或删除那条注释）。
- **代价**：每个新插入的 USB 设备都会被 DM 打开一次读身份，身份不同就立即关掉，不拿接口。只有存在已拔出的按节点借出设备时才这样做。
- **日志**：借回时照旧 `dm: usb-pt <新端口> back on <节点>`；如果端口变了，先打印一行 `dm: usb-pt <旧端口> now on <新端口>`（或同义）。身份不同的设备插在**原来的端口**上时，仍打印身份检查片的拒绝行；插在别的端口上的无关设备不打印任何东西。

## 不做

- 按端口路径借出的设备跟着设备走。
- 拔出期间同一个设备的多个副本（同身份）同时出现：取第一个。

## 验收

1. **host 测试**：
    - 按节点借出、拔出后，同一设备出现在另一个端口：借回，`p->port` 变成新端口，日志有 now on 和 back on 两行；之后再拔出、插回到新端口照常；
    - 另一个端口上出现身份不同的设备：不打开以外的任何 usbfs 请求，不打印，不借；
    - 新端口被另一个借出的设备占着：不借；
    - 速度类别不同：不借，打印说明，没有 claim；
    - 按端口路径借出的设备出现在另一个端口：不借（行为不变）。
2. **Linux gate**：按节点借出第一块 U 盘（Service VM 的 2-2），拔出后插到 Service VM 的另一个 SuperSpeed 口（QMP `device_add ... port=N`）：VM2 重新识别并读出内容，DM 日志有 now on 行。
3. **全量门禁**：逐项单独跑，日志放进本片自己的目录；另加 `test-x86-dm`（svm、vmx）；两份 gate 镜像换 DM 并重新 pin。

## RED 之后补定（2026-12-14）

- **哪些 uevent 会去试**：已拔出、记下了身份的设备，看 DEVPATH 最后一段是合法端口路径的 usb_device add/bind。根集线器（`usb2`）不打开。按端口路径借出的设备只看自己的端口，别的端口连节点都不打开。
- **新端口被占**：`pt_port_lent(新端口)` 为真（包括按端口路径借出、还没插上的设备）时不借，不打印。
- **速度**：只在端口变了、身份相同之后检查，读 `/sys/bus/usb/devices/<新端口>/speed`，≥5000 算 SuperSpeed。速度类别不同或读不到时不借，打印 `dm: usb-pt <旧端口> back on <新端口> at another speed, not lent`，不发 usbfs 请求。
- **借回成功后才**打印 `dm: usb-pt <旧端口> now on <新端口>`，再把 `p->port` 改成新端口，然后打印 `back on`。借出失败（例如 add 时拿接口失败）不打印，端口也不改，由随后的 bind 再试。
- **打开不相干的设备**：已拔出的按节点借出设备存在时，其他设备（包括别的端口上的 hub）的 add/bind 会被打开一次，读完身份就关掉，不发 ioctl。
- **gate**：QEMU 默认按端口路径生成 serial，所以换口插回时 `device_add` 要带上原来的 serial，否则身份对不上。插到 Service VM 的 QEMU 4 号口（2-4）。

## 审查后补定（2026-12-14）

- **回来失败仍占着端口**：已拔出的设备回来失败时，`pt_back` 交还已拿的接口，`released` 置 1，但设备仍是 gone、仍在等这个端口。`pt_port_lent` 改为把“未交还或已拔出”的设备都算作占着端口（`(p->gone || !p->released)`）。否则同一次 uevent 里，跟着身份换口的设备先被借到这个端口上，原来占着端口的设备再走同端口分支，把同一个设备再 `DISCONNECT_CLAIM` 一次（借两次）。
- **PRODUCT 预筛**：换口候选不再打开每个新插入的 usb_device。usbcore 的 usb_device uevent 带 `PRODUCT=%x/%x/%x`（idVendor/idProduct/bcdDevice，小写十六进制，无前导零；`drivers/usb/core/driver.c` `usb_dev_uevent`）。按记下的身份拼出同样格式的字符串比较，不同或没有 `PRODUCT` 就不打开。原因：usbfs 的 `open` 要拿设备锁（usbcore 在 generic driver 和接口 probe 期间一直持有），还会 autoresume 设备，打开无关的慢设备会卡住 DM 主循环。同端口分支不变：仍然打开，拒绝行照旧。通过预筛的设备在 `open` 时仍可能等它自己的设备锁。
- **旧端口的 serial**：host 测试里设备拔出后，旧端口 2-3.4 的 sysfs `serial` 也随之消失；`pt_id` 若误读旧端口，换口借回就会失败，测试能抓到。
- **gate 的盘用显式短 serial**：第一块盘从一开始就带 `serial=hyper-usb-one`（Makefile 的 `-device`，以及之后每次 QMP `device_add`）。QEMU 默认 serial 由端口路径生成，超过 20 个字符；usb-storage 把显式 serial 交给内部创建的 scsi-hd，scsi-disk 在没有 `device_id` 时用 serial 作默认 `device_id`，超过 20 个字符就拒绝（`hw/scsi/scsi-disk.c`），而 usb-storage 没有 `device_id` 属性可单独设置。身份一段的语义不变：同一块盘 serial 相同，第二块盘 `hyper-usb-two` 被拒。
