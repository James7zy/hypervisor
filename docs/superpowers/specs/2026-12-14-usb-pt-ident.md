# USB 直通：按节点借出的设备，插回时核对身份

> 日期：2026-12-14。Jira HV-66（重开）。[插回报告](../../reports/2026-12-14-usb-pt-replug.md) 起一直留着的缺口：“插回的设备不做身份检查”。时间盒约 3 小时。

## 背景

- 插回片之后，借出的设备一拔掉，DM 就盯着它原来的端口路径；之后这个端口上出现的 usb_device，不论是什么，都会被重新借给 VM2。
- 两种借法的意思不同：
    - `--vusb-pt /dev/bus/usb/BBB/DDD`（按节点）：借的是**这一个设备**；
    - `--vusb-pt 2-1`（按端口路径）：借的是**这个端口**，插什么借什么，与 ACRN 按物理端口映射一致。
- 所以按节点借出时，拔掉后在同一端口插上别的设备（例如用户自己的键盘），也会被 VM2 拿走，Service VM 失去它。这是本片要关的口子。

## 设计

- **身份**：设备描述符里的 idVendor、idProduct、bcdDevice，加上 sysfs 的 `serial`（没有这个文件算空串）。按节点借出时记下；插回时在 `pt_take` 之前读新设备的身份并比较。
    - 读法：设备描述符从 usbfs 文件读（打开 usbfs 节点后 `read` 得到的前 18 字节就是设备描述符），`serial` 从 `/sys/bus/usb/devices/<端口路径>/serial` 读（`open` + `read`，与端口路径片相同）。
- **按节点借出**：身份不同时不借，关掉新打开的文件，不拿接口，设备留在 Service VM。DM 打印一行 `dm: usb-pt <端口路径> back as another device, not lent`（或同义），端口保持空着，继续等原来的设备回来。
- **按端口路径借出**：不比较身份，行为不变。DM 启动时设备不在的情况本来就没有身份可比。
- 不加新的抽象：身份放在 `struct usb_pt` 里，比较放在 `pt_back` 里。

## 不做

- 设备从另一个端口回来（仍只盯原来的端口路径）。
- 用户指定的身份（例如 `vid:pid` 参数）。

## 验收

1. **host 测试**：
    - 按节点借出后拔掉，同一端口回来的是同一设备（身份相同）时照常借回；
    - 回来的是 vid/pid 不同、bcdDevice 不同、serial 不同的设备时都不借：没有 claim、没有新的 fd 事件源、端口仍空、不发事件，stdout 有拒绝的那一行，新打开的文件已关闭；
    - 之后原来的设备再回来时照常借回；
    - 按端口路径借出时，换了设备也照常借回。
2. **Linux gate**：按节点借出第一块 U 盘，`device_del` 后在同一端口插上第二块 U 盘（serial 不同）：VM2 的端口仍空，第二块 U 盘留在 Service VM（被 Service VM 的 usb-storage 绑定），DM 日志有拒绝的那一行；再拔掉它、插回第一块 U 盘：VM2 重新识别并读出内容。
3. **全量门禁**：逐项单独跑，日志放进本片自己的目录；另加 `test-x86-dm`（svm、vmx）；两份 gate 镜像换 DM 并重新 pin。

## RED 之后补定（2026-12-14）

- **身份怎么读**：设备描述符第 8–13 字节（idVendor、idProduct、bcdDevice）用 `pread` 从偏移 8 读。usbfs 的 `read` 会推进文件位置，用 `read` 读完，`pt_take` 后面就从错误的位置开始。serial 读 sysfs 的原始内容，文件不存在算空串。
- **只在按节点借出、端口已知时记下身份**。端口未知的节点借出，本来就不会被插回，不涉及身份。
- **拒绝那一行**：`dm: usb-pt <端口路径> back as another device, not lent`。每个匹配的 uevent 打印一次；真实插入时内核会发 add 和 bind 两个 uevent，所以可能打印两次，接受，不另加去重状态。
- **gate 的验收改法**：Service VM 的镜像里没有 usb-storage 模块（它们只在 VM2 的 initrd 里），验不了“被 Service VM 的 usb-storage 绑定”。改为验“第二块盘在 Service VM 里枚举出来，并且它的接口没有被 usbfs 认领”，这同样能证明 DM 没有拿走它。

## 审查后补定（2026-12-14）

- **身份可以被冒充**：身份是设备自己报告的 idVendor、idProduct、bcdDevice 和 serial，抄了别的设备这四项的设备会被当成原设备借出。这是设计上的边界，`usb_pt.c` 头注释的 `ponytail:` 写明：借出需要防恶意设备时再改。
- **`PT_ID_LEN`**：身份缓冲区长度 `6 + 64` 写成一个宏，`struct usb_pt` 的 `id[]`、`pt_id` 的清零和 serial 的读长度（`PT_ID_LEN - 7`，留一个结尾的 0）都用它。serial 超过这个长度时截断，两次读法相同，比较仍然有效。
- **gate 等第二块盘离开**：`device_del usbstickb` 之后，先等 Service VM 里 `/sys/bus/usb/devices/<第二块盘的端口>` 消失，再查第一块盘的节点，和空端口那一步等第一块盘的端口消失一样。
