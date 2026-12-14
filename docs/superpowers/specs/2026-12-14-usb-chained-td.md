# xHCI 链式 TD 与 U 盘直通：设计

> 日期：2026-12-14。HV-66（DM-018）第 6 片。上一片见 [经 usbfs 直通](2026-12-14-usb-passthrough.md)。
> 参考：xHCI 1.2 §4.11.2.1（TD 与 Chain 位）、§4.10.1.1（Short Packet）；Linux 6.12 `drivers/usb/host/xhci-ring.c`（`queue_bulk_sg_tx` 的 CH/ISP/IOC 设置、`process_bulk_intr_td` 计算 `actual_length`）；QEMU `hw/usb/hcd-xhci.c`（`xhci_xfer_report`）。

## 目标与范围

- **目标**：Service VM 上的 U 盘经 `--vusb-pt` 直通给 VM2 后，VM2 能读写。
- **为什么现在做**：`xhci.c` 一个 TD 只接受一个 TRB，`ponytail:` 注释写明“有需要它的设备（存储）时再做”。上一片的直通让存储成了现实需求：Linux 的 usb-storage 走 scatter-gather（xHCI 的 `sg_tablesize` 不受限），一次 bulk 传输由多个 CH=1 的 Normal TRB 组成，现在会被当成 TRB Error。
- **范围内**：
    - bulk 和 interrupt 端点的链式 TD：Normal TRB 以 CH 位串起来，中间可以夹 Link TRB；
    - QEMU 场景：Service VM 的 qemu-xhci 上加一个 `usb-storage`，经 `--vusb-pt` 直通给一次单独启动的 VM2，VM2 用 usb-storage + sd 读写。
- **范围外**：
    - 控制传输的链式 Data Stage。Linux 6.12 `xhci_queue_ctrl_tx` 只发一个 Data Stage TRB，所以 CH=1 的 Data Stage 仍报 TRB Error；
    - Event Data TRB（Linux 不用，遇到即 TRB Error）；
    - UAS（streams）、等时传输、热插拔、多个直通设备。

## 设计模式

- **不改 `usb_dev_ops`（Strategy 保持原样）**：
    - 控制器把整个 TD 收集到一块连续的 bounce 缓冲区，再调用一次 `data()`；IN 方向完成后，按 TRB 顺序把数据散回各段；
    - tablet 和 usb_pt 都不用改：它们本来就按“一次传输一块缓冲区”工作，usb_pt 会自己拷进 URB；
    - DM 单线程，`data()` 同步返回，所以整个控制器共用一块 bounce 就够；
    - 被 NAK 的 TD 下次重跑时重新收集。OUT 数据来自 guest 内存，内容不变。
- **放弃 iovec 接口**：给 `data()` 传 iovec 可以省一次拷贝，但两个设备实现都得改，而 usbfs 的 URB 本身也要求一块连续缓冲区，省不下来。
- 只有一个 TRB 的 TD 仍然直接使用 guest 缓冲区（含 IDT），行为与现在逐字节相同。

## TD 的解析与完成

```mermaid
sequenceDiagram
    participant G as guest xhci-hcd
    participant X as xhci.c ep_run
    participant D as usb_dev (usb_pt)
    G->>X: 门铃 (DCI)
    X->>X: 从 deq 沿 CH 位走完整个 TD（本地 at/cyc，跳过 Link）
    alt TD 还没写完（某个 TRB 的 cycle 不对）
        X-->>G: 什么也不做，等下一次门铃
    else TD 不合法 / 超过上限
        X-->>G: TRB Error，端点 Halted
    else 完整
        X->>D: data(ep, bounce 或直通缓冲区, 总长)
        alt -EAGAIN
            D-->>X: NAK，deq 不动
            D->>X: wake(ep)（URB 完成）
            X->>D: 重新收集，再次 data()
        end
        D-->>X: 实际字节数 n
        X->>X: IN：把前 n 字节散回各 TRB 的缓冲区
        X-->>G: Transfer Event（规则见下）
        X->>X: deq 移到 TD 之后
    end
```

- **TD 的边界**：从 `deq` 开始，CH=1 的 TRB 后面接同一个 TD 的下一个 TRB，CH=0 的 TRB 是 TD 的最后一个。Link TRB 照常跟随，不计入 TD。
- **不合法，报 TRB Error（端点 Halted，事件指向 TD 的第一个 TRB）**：
    - TD 里有非 Normal 的 TRB；
    - CH=1 的 TRB 上有 IDT（IDT 只对单 TRB 的 TD 合法）；
    - TD 的总长超过上限 `XHCI_TD_MAX`（1 MiB，即 Linux usb-storage 在 SuperSpeed 下最大一次的 2048 个扇区）；
    - TD 的 TRB 数超过 `XHCI_TD_TRBS`（2064）。Linux usb-storage 的 `sg_tablesize` 是 `SG_MAX_SEGMENTS`（2048），`queue_bulk_sg_tx` 还会在每个 64 KiB 边界多切一段，1 MiB 内最多 16 处。上限要容得下普通 guest 的 TD：例如 `O_DIRECT` 读 1 MiB、缓冲区起点不在页边界时，就有 257 个 TRB；
    - 超过任一上限时 DM 打一行日志。两个上限都用 `shortcut:` 注释写明，guest 的 TD 超出时再放宽（例如管理员调大 `max_sectors`）。
- **还没写完**：TD 中途遇到 cycle 不符的 TRB，不处理也不报错，`deq` 不动。guest 写完后会再按门铃。
- **完成事件**（按 Linux `process_bulk_intr_td` 计算 `actual_length` 的方式定）：
    - 设备搬了 n 字节，按 TRB 顺序摊到各 TRB 上；
    - 没有短包时：每个带 IOC 的 TRB 一个 Success 事件，残留为 0；
    - 短包落在第 k 个 TRB 上，k 是第一个没被填满的 TRB。n 恰好落在两个 TRB 的边界上时，k 是边界后那个一字节也没拿到的 TRB；长度为 0 的 TRB 算已填满：
        - k 之前带 IOC 的 TRB 照常报 Success；
        - k 自己带 ISP 或 IOC：报一个 Short Packet 事件，指向 k，残留为 k 的长度减去 k 拿到的字节数。Linux 据此算出 `actual_length = 前面各 TRB 长度之和 + k 拿到的字节数`；
        - k 两者都没有，而 TD 最后一个 TRB 带 IOC：Short Packet 事件指向最后一个 TRB，残留为整个 TD 的残留。Linux 按 `requested - remaining` 算出同样的长度。QEMU 在这里只报最后一个 TRB 自己的残留，与 Linux 的算法不符，这里不照搬；
        - k 之后的 TRB 不再报事件，`deq` 越过整个 TD。
    - stall：事件指向 TD 的第一个 TRB，与现在一致。
- **取消**：Stop Endpoint 等不变。被 NAK 的链式 TD 的 `deq` 仍在它的第一个 TRB，`cancel` 和 Set TR Dequeue 的语义不变。

## QEMU 场景（Linux gate）

- **QEMU 参数**：Service VM 的 qemu-xhci 再挂一个 `usb-storage`，后端是 `$(LINUX_BUILD_DIR)` 里一个 4 MiB 的 raw 文件。Makefile 在启动前生成这个文件，内容是确定的图样。
- **Service VM**：不加载 usb-storage。按 VID:PID `46f4:0001` 在 sysfs 里找到它的 usbfs 节点，不写死设备号。
- **单独启动一次 VM2**：只带 `--vusb-pt <U 盘的节点>`。QEMU 的 usb-storage 在 qemu-xhci 上是 SuperSpeed 设备，所以挂到端口 3，在 VM2 里是 2-1。
- **VM2 里的检查**：
    1. 加载 `scsi_common`、`scsi_mod`、`sd_mod`、`usb-storage`，出现 `/dev/sda`，大小为 4 MiB；
    2. 读开头 256 KiB，与图样一致（比较 md5）；
    3. 用 `conv=fsync` 在 1 MiB 偏移处写 256 KiB 新图样，读回一致；
    4. 关掉 VM2 后，测试脚本直接读 host 上的后端文件，确认 1 MiB 偏移处就是新写的内容。
- **DM 的计数**：退出时打印的 USB 计数非零，并在 gate 输出里报出来。
- **gate 镜像**：内核配置加 `SCSI=m`、`BLK_DEV_SD=m`、`USB_STORAGE=m`。`SCSI_MOD` 从 y 变成 m 会改动 Image，所以 Image 和 `vm2/Image` 一起换；已有模块逐字节不变。四个新模块只放进 vm2 的 initrd。

## 验收

- **host 测试 `xhci_test`**：
    - 多 TRB 的 IN TD，中间夹一个 Link TRB：数据按段散回；只有最后一个 TRB（IOC）有事件；
    - 短包落在中间 TRB（ISP）上：事件指向它，残留正确，后面的 TRB 没有事件，`deq` 越过整个 TD；
    - 短包落在没有 ISP 的 TRB 上：事件指向带 IOC 的最后一个 TRB，残留是整个 TD 的残留；
    - 多 TRB 的 OUT TD：设备收到的是按序拼起来的数据；
    - TD 没写完：不处理，等补齐后按门铃才处理；
    - 被 NAK 的链式 TD，`wake` 之后完成；
    - TRB Error：TD 里混入非 Normal TRB、CH 加 IDT（包括 IDT 出现在 TD 的后续 TRB 上）、超过 `XHCI_TD_MAX`、超过 `XHCI_TD_TRBS`；
    - 多 TRB 的 TD stall：事件指向 TD 的第一个 TRB；
    - 短包 TD 的最后一个 TRB 没有 IOC，短的 TRB 也没有 ISP 和 IOC：不报事件，`deq` 越过整个 TD；
    - OUT 链式 TD 被 NAK，`wake` 之后完成，设备收到的数据正确；
    - 单 TRB 的 TD 行为不变（现有断言全部保留）。
- **变异测试**：新代码的分支全部杀死；ASan 和 UBSan 无报告。
- **Linux gate**：上面的场景通过；`make test`、`make test-linux`、x86 门禁不回退。

## 计划

1. 关卡①：主会话（架构师）出 spec 和 gate 镜像。镜像是内核与 initramfs 的准备工作，不是本片的产品代码。
2. RED：测试专家 subagent 按上面的验收写 host 测试和 Linux gate 场景，提交本片唯一的 test 提交。先确认在现有实现上失败。
3. GREEN：研发 subagent 在 `xhci.c` 实现，自测并跑变异。
4. 关卡②：测试专家 subagent 跑独立门禁，审查 subagent 只读审查。
5. 主会话裁决、合入、推送、同步 Jira。
