# DM：USB 直通的控制传输改为异步

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

`usb_pt.c` 用 `USBDEVFS_CONTROL` 同步执行 Guest 的控制传输，每个最长 1 s（`PT_CTRL_MS`）；xHCI 模型一次门铃最多走 4096 个 TRB。
设备不应答时，Guest 一次门铃就能停住 DM 主循环，这个 VM 的全部设备跟着停住，SIGTERM 也得不到响应。两种最坏情形：

- 普通控制请求：4096 个 TRB 可以放 2048 个 Setup+Status 的 TD，每个 1 s，约 34 分钟。
- 全是 `SET_INTERFACE`：usbcore 对它的超时是 5 s（`USB_CTRL_SET_TIMEOUT`），不受 `PT_CTRL_MS` 约束，2048 × 5 s，约 2.8 小时。`CLEAR_HALT` 相同。

bulk 与 interrupt 传输早已是异步 URB。来源：[DM 不可信输入随机测试](2026-12-26-dm-guest-input-fuzz.md)的已知缺口 1。

## 决定（已按 RED 的核实定稿）

- 普通控制传输改用控制类型的 URB，走 bulk 已有的路径：后端返回“未完成”，xHCI 的 EP0 停在这个 TD，回收 URB 后继续。
  门铃处理因此不再等待设备。复用现有的取消、拔出和重新挂接逻辑，不另造状态机。
- 超时由 Guest 决定：Guest 驱动超时后会发 Stop Endpoint / Reset Endpoint，走现有的取消路径。DM 不再自设 1 s 上限。
- `SET_INTERFACE` 与 `CLEAR_FEATURE(ENDPOINT_HALT)` 只能用 usbfs 的同步调用：限制每次主循环最多执行一个，其余下一轮再做。
- “下一轮再做”的机制从 virtio 提到 DM 核心（~~`core/dm.c`~~ `core/dm_later.c`，声明在 `dm.h`；2026-12-26 补：为什么单独成文件见“机制”）：一个事件源，挂起的回调下一轮各执行一次。
  virtio 的重新排队与 USB 的同步调用共用，事件源总数不变（20）。
- 后端接口：`request` 可以返回 `-EAGAIN`，完成时用端点 0x80 唤醒；xHCI 据此把 TD 留在原处。控制 URB 的端点统一填 0x80，与取消、重新挂接的下标一致。
- IN 数据先落在 DM 自己的缓冲，TD 完成时才写 Guest 内存；取消后不写。
- 请求在途时 Guest 用 Reset Endpoint 换上新的 TD，不得拿到旧请求的结果。
- 限制：每轮仍可能被一次 `SET_INTERFACE` / `CLEAR_HALT` 阻塞至多 5 s（usbcore 的超时），代码里用注释写明。
- 模拟的 HID 设备仍然同步应答，行为不变。

不做：打开设备时的那次同步 `GET_CONFIGURATION`（DM 启动阶段，由 Service VM 触发）；isochronous 传输。

## RED 改正了计划的哪些地方

RED 对照代码、Linux 6.12 的 usbfs 和 xHCI 规则核实了计划，改了 6 处（证据在 `rk3588-gates/usbctl/red/scope.md`）：

1. **EP0 的端点号**：usbfs 回收时不回写 `endpoint`，DM 按自己填的值唤醒；`xhci_wake` 对 0 不做事，`dev_cancel` 把 DCI 1 映射成 0x80。填 0 的话 EP0 永远醒不来，所以填 0x80。
2. **URB 的缓冲布局**与 bulk 不同：前 8 字节是 setup，数据阶段在后。被 DISCARD 的 URB 回收时 usbfs 仍会拷出已传的字节，所以 IN 数据不能直接用 Guest 内存。
3. **后端接口**：`request` 原来只有“字节数或 -1”，负值一律当 STALL。加 `-EAGAIN`，`control_td` 遇到它返回 0，TD 留在原处。
4. **“一轮”从哪来**：`usb_pt` 看不到轮的边界，需要一个循环源；而 `DM_FD_SOURCES` 在全部设备的配置下已经用满 20。于是泛化 virtio 已有的“下一轮再服务”源，总数不变。
5. **同步调用的上限是 5 s，不是 1 s**，最坏情形因此是 2.8 小时，不是 34 分钟。
6. **旧完成错配**：请求在途时 Guest 改坏同一个 TD，EP0 以 TRB Error 停住；Reset Endpoint 原来不取消，换上新 TD 后第一次 `request` 会拿到旧 URB 的结果。
   RED 建议在完成时比较 setup；GREEN 改成 Reset Endpoint 调 `dev_cancel`，对所有端点都成立。

RED 还指出测试没覆盖“同一轮里回调做了一次同步调用、门铃又要做一次”，GREEN 补上了（下文变异 G）。

## 机制

```mermaid
sequenceDiagram
    participant G as Guest 驱动
    participant X as xhci.c
    participant P as usb_pt.c
    participant U as usbfs
    participant L as dm_later
    G->>X: 门铃（EP0 上的控制 TD）
    X->>P: request(setup, buf, len)
    P->>U: SUBMITURB（CONTROL，endpoint 0x80）
    P-->>X: -EAGAIN
    X-->>G: 门铃返回，TD 留在原处
    U-->>P: 完成（文件 POLLOUT），pt_reap
    P->>X: wake(0x80)
    X->>P: request（同一个 setup）
    P-->>X: 字节数（IN 从 DM 缓冲拷进 buf）
    X-->>G: Short Packet / Success 事件
    Note over P,L: SET_INTERFACE / CLEAR_HALT：本轮额度已用则 deferred，dm_later 下一轮复位额度并 wake(0x80)
```

### dm_later：下一轮再做

- `dm_later_init` 建一个 eventfd 源；`dm_later(l)` 把回调排进队列，写 eventfd。下一轮这个源按排队顺序把回调各执行一次，都在主循环线程上。
- 已排队的不重复排；执行期间再排的等再下一轮（执行前先清空队列）。
- `main.c` 在任何设备之前加这个源，所以它的回调是一轮里的第一个。
- virtio 的队列经它重新排队，virtio 自己的源和链表删掉；DM 的源仍是 20 个。
- **单独成文件的原因**：一些 host 测试（如 `virtio_test`）自己 stub 了 `dm.c` 的 `dm_add_fd` 等函数，又链接 `virtio.c`。机制放进 `dm.c` 就得把 `dm.c` 一起链进来，与这些 stub 冲突；现在这些测试改为链接 `dm_later.c`。

### 控制 URB 的布局

状态放在 `p->ep[ep_index(0x80)]`（第 16 项），与 bulk 共用 `busy`、`done`、`drop` 和 `cancel_one`。

| 字段 | 值 |
|---|---|
| `type` | `USBDEVFS_URB_TYPE_CONTROL` |
| `endpoint` | `0x80`（`PT_EP0`） |
| `buffer` | DM 自己的缓冲，按需 `realloc` 到 `8 + len` |
| 字节 0–5 | Guest 的 setup 原样 |
| 字节 6–7 | `len`：Guest 的 `wLength` 与 Data TRB 长度取小（`control_td` 算好） |
| 字节 8 起 | OUT：提交时拷入 Guest 的数据；IN：留给设备 |
| `buffer_length` | `8 + len`（usbfs 要求至少这么多） |
| `usercontext` | 这一项 `pt_ep` |

完成时 `status` 非 0 当 STALL；否则取 `actual_length` 与 `len` 的小者，IN 从 `buf + 8` 拷进 Guest 缓冲。

### 每轮的额度

- 一个全局标志 `pt_spent`，所有借出设备共用：一轮至多一次 `SET_INTERFACE` 或 `CLEAR_HALT`。
- 已用时，这个设备的 EP0 标 `deferred`，返回 `-EAGAIN`；TD 不另存，下一轮重跑即重问。
- 用掉额度时排一次 `dm_later`。下一轮的第一个回调复位额度，并唤醒所有 `deferred` 设备的 EP0。
- 额度从一轮的第一个回调起算：回收回调里做了一次调用，同一轮后面门铃的那次就等到下一轮。
- 其他端点不受影响，照常运行。

### 拆除路径

| 情形 | 做法 |
|---|---|
| Stop Endpoint（EP0） | `pt_cancel` 先回收已完成的（先结束该 TD，与 bulk 一致），再 DISCARD 在途的；清 `deferred`，被推迟的调用不再执行 |
| Reset Endpoint | 新增：对停住的端点调 `dev_cancel`，丢弃它在途的请求 |
| Reset Device、Disable Slot、控制器复位 | 经 `dev_cancel(…, 0)` 或 `cancel(-1)`，覆盖 EP0 |
| 拔出 | usbfs 答 `ENODEV`，置 gone，之后不再 DISCARD；重插时 `ep[]` 与 `deferred` 复位，旧 URB 随旧文件消失 |
| DM 正常退出、借出中途失败 | 归还接口前先 DISCARD 在途的控制请求：释放接口不会杀掉发给设备本身的请求 |

被丢弃的请求不产生事件，也不写 Guest 内存。

### Guest 看到什么

- **Linux**：`usb_control_msg` 超时（常用 5 s）后 `usb_kill_urb`，xhci-hcd 对 EP0 发 Stop Endpoint 和 Set TR Dequeue，DM 丢弃请求，驱动得到超时错误。以前是 DM 1 s 后回 STALL。
  （依据 RED 对 Linux 6.12 源码的阅读；QEMU 门禁没有构造这个情形。）
- **从不取消的 Guest**：这个设备的 EP0 一直停在那个 TD；它的其他端点、其他借出设备、VM 的其他设备和 SIGTERM 都照常。只伤它自己。DM 退出时丢弃这个请求。

## 测试

`xhci_test` 的假 usbfs 按 Linux 6.12 `proc_do_submiturb` 校验控制 URB；URB 只能从提交它的文件回收；`loop_pass()` 模拟一轮主循环。用例：

- 在途时门铃返回、无事件，其间命令、本设备的 interrupt IN、另一设备照常；完成后在一轮里回收，先数据，后 Short Packet 与 Success。
- OUT 带数据、无数据的 SET_IDLE；`-EPIPE` 时 Stall Error，Guest 缓冲不动。
- Stop（已完成未回收、在途两种）、Reset Device、Disable Slot、HCRST、拔出：丢弃，无事件，不写 Guest，下一个请求有自己的 URB。
- Guest 改坏 TD、EP0 停住后，Reset Endpoint 丢弃旧答复，下一个 TD 有自己的 URB。
- DM 退出时先 DISCARD 在途请求，再释放接口。
- `SET_INTERFACE` / `CLEAR_HALT`：每轮至多一次，按顺序全部完成；被推迟时 Guest 停 EP0，这次调用永远不发生；回调里的一次调用让同一轮的门铃等待。
- 拔出时留一个控制请求在途，重插后的第一个请求有自己的 URB。
- 既有用例只改成“容许晚一轮应答”。

结果（`rk3588-gates/usbctl/`）：

- RED：`xhci FAIL (1302 assertions)`，11 条新断言失败，其余照常。
- 三个提交逐个跑 `make host-test` 都通过，`xhci` 依次 1193、1210、1447 条断言（评审补测后）；最终树 `virtio PASS (104 assertions)`。
- 变异（`green/mutants.txt`）：

| 变异 | 失败断言 |
|---|---|
| A：Reset Endpoint 不取消 | 1 |
| B：不限额度 | 2 |
| D：退出时不先 DISCARD | 1 |
| E：取消时不清 `deferred` | 0（存活） |
| G：回调里的调用不计入本轮 | 2 |

评审补测后又加了 H–L 五个变异，全部被抓到。E 存活，推测原因：控制器不会在已停的 EP0 上重跑 TD，多余的唤醒没有可见效果，这行清除只是防御（推断，未单独验证）。

### 门禁、上板与评审

- 镜像只换 `hyper-dm`：arm64 `5faaa88c` → `e4d15fa3`，x86 `aac1c0ca` → `8309a63f`。hypervisor 二进制不变。
- D，新 DM，全部通过：`make test-linux` ×2、x86 DM 与 x86 Linux 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee`、`make test`。
- 真正用到借出 USB 设备的只有 arm64 的 `make test-linux`：键盘与 U 盘的借出、读写、拔插、换口、同时借两个、DM 被 `kill -9` 后归还。
  x86 门禁不借出 USB 设备，USB 部分的新代码在 x86 上只编译、未运行。
- USB 存储新旧 DM 交替各 3 次的中位数：枚举 1.86 → 1.86 s，读 7.06 → 7.49 MB/s，写 15.76 → 16.16 MB/s，差别在波动之内。
- RK3588（1 次上电）：Linux 回归通过。板上没有借出的 USB 设备，只验证不回归。
- 独立评审：PASS。指出的测试缺口（同一轮重复排队、执行顺序、缓冲增长到临界大小、TD 改短、两个设备分额度）已补，对应的变异都被抓到。
  评审后只改了测试、注释与提交信息，两个 DM 的二进制逐字节不变。

## 已知缺口

1. **每轮仍可能等一次 `SET_INTERFACE` / `CLEAR_HALT`，至多 5 s**，这一轮 SIGTERM 和其他设备也跟着等。设备真的慢时，改成专门的 worker 线程（`usb_pt.c` 头部的 `ponytail:` 注释）。
2. **额度是全局的**：一个设备的 Guest 不停发这类请求，另一个借出设备的同类请求在此期间可能一直轮不到（每轮按固定顺序唤醒）。两个设备都借给同一个 Guest，只伤它自己；需要时改成轮换起始设备。
3. **QEMU 门禁里没有慢应答的 USB 设备**，异步与取消语义只由 host 测试保证，门禁只验证不回归。要构造慢设备，最小的路线是：
   - Service VM 内核开 `USB_GADGET`、`USB_DUMMY_HCD`、`USB_RAW_GADGET`，用户态程序在 EP0 上故意晚答，再重编内核、换钉住的镜像；
   - 或者用 usb-redir 接一个晚答的服务端，但本机的 QEMU 没有链接 libusbredirparser（D 上未核对）。
4. **请求在途时 Guest 把 Setup TRB 改成另一个合法请求**，完成后得到的是旧请求的结果：完成时不比较 setup。只伤 Guest 自己（推断，未测）。

另有一处 Guest 可见的变化：数据阶段超过 4 KiB 的控制请求，原先被 usbfs 的同步调用拒绝（Guest 看到 stall），现在会送到设备。
