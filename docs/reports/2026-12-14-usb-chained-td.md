# xHCI 链式 TD 与 U 盘直通：切片报告

> 日期：2026-12-14。HV-66（DM-018）第 6 片。设计见 [spec](../superpowers/specs/2026-12-14-usb-chained-td.md)；上一片见 [经 usbfs 直通](2026-12-14-usb-passthrough.md)。本片是 subagent 分派试行（HV-297）下的第一个切片。

## 改了什么

| commit | 内容 |
|---|---|
| `5fe8fd19` | `xhci.c`：`normal_trb` 换成 `normal_td`。<br>• 用本地的 dequeue 指针和 cycle 走完整个 TD，跨 Link TRB；TD 没写完时什么也不消耗。<br>• 多 TRB 的 TD 收集进控制器的 1 MiB bounce 缓冲区，调一次 `data()`，IN 数据再散回各段；单 TRB 的 TD 行为逐字节不变。<br>• 上限 2064 个 TRB、1 MiB，超出时打日志并报 TRB Error。<br>• `usb_dev_ops` 不变。 |
| `90232ddc` | host 测试扩到 645 条断言。<br>Linux gate：Service VM 的 qemu-xhci 上加一个 QEMU usb-storage（后端是 Makefile 每次生成的 4 MiB 图样文件），单独启动一次 VM2，用 `--vusb-pt` 借给它。<br>gate 镜像：<br>• 内核加 SCSI、sd、usb-storage 模块。`SCSI_MOD` 从内建改成模块会改动 Image（`2f10d95c` → `b18aec3a`），已有模块逐字节不变。<br>• initramfs `4f91fba5` → `76cdc096`：`vm2/Image`、`vm2` initrd（加 4 个模块）和 `/hyper-dm` 都换了。<br>• 本机和 D 都已更新，备份为 `*.pre-storage`（换镜像之前的 pin）和 `*.pre-usbtddm`。 |

## 设计要点

- **不改设备接口**：
    - 控制器把 TD 拼成一块连续缓冲区交给设备，tablet 和 usb_pt 都不用改；
    - usbfs 的 URB 本来就要一块连续缓冲区，改用 iovec 接口也省不掉这次拷贝。
- **完成事件按 Linux `process_bulk_intr_td` 的算法定**：
    - 短包落在第 k 个 TRB 上：k 带 ISP 或 IOC 时，事件指向 k，报 k 自己的残留；
    - 两者都没有时，事件指向带 IOC 的最后一个 TRB，报整个 TD 的残留；
    - QEMU 在这里只报最后一个 TRB 自己的残留，这里不照搬。
- **TRB 上限 2064**：Linux usb-storage 的 `sg_tablesize` 是 `SG_MAX_SEGMENTS`（2048），每个 64 KiB 边界还会多切一段，1 MiB 内最多 16 处。

## 已接受的差异

- **`shortcut:`**：
    - 一个 TD 至多 2064 个 TRB、1 MiB，超出时打日志并报 TRB Error；
    - 管理员调大 `max_sectors` 时可能超出，届时再放宽。
- **`ponytail:`**：
    - 控制传输的 Data Stage 只接受一个 TRB（Linux 6.12 只发一个）；
    - 不支持 Event Data TRB、streams（UAS）和等时传输。
- 每个控制器带 1 MiB 的 bounce 缓冲区和约 49 KiB 的段表，用 calloc 分配。
- NAK 期间每次门铃都会重新收集 OUT 数据，只多耗 CPU。

## 验证

- **host 测试 `xhci_test`：645 条断言。** 覆盖：
    - 跨 Link 的 IN TD；
    - 中间 TRB 短包（ISP 或 IOC）、边界短包、长度为 0 的 TRB、回退到最后一个 TRB 的短包，以及不报事件的短包；
    - OUT TD；
    - 没写完的 TD；
    - IN 和 OUT 被 NAK 后经 `wake` 完成；
    - 多 TRB 的 TD stall；
    - 五种 TRB Error，以及上限两侧（2064 和 2065 个 TRB，1 MiB 和多 1 字节）。
- **变异测试**：新代码 31 个变异，杀死 28 个。剩下 3 个是等价变异，只影响是否多做一次拷贝：IN 也收集、单 TRB 也收集、OUT 也散回。另有 3 个因代码冗余而存活，已删掉冗余代码。
- **ASan + UBSan（含 `bounds-strict`）**：无报告。
- **Linux gate**：VM2 看到 Service VM 的 U 盘 `/dev/bus/usb/002/002`（`46f4:0001`，5000 Mbit/s），挂在端口 3：
    - usb-storage 和 sd 绑定，`/dev/sda` 4 MiB；
    - 开头 256 KiB 读出的内容与 Makefile 写入的一致；
    - 在 1 MiB 处 fsync 写 256 KiB，读回一致，host 的后端文件里也能找到这段数据；
    - DM 计数：7 条命令、94 个事件、89 个中断。
    - 现有的 tablet 和键盘场景不变。
- **门禁** @`90232ddc` 全部 rc=0：host-test、test-linux、test-x86（svm）、test、vmx、rk3588 build。由测试专家 subagent 在 detached worktree 上独立跑，QEMU 门禁在 D 上。

## 试行度量（HV-297）

1. **新派 subagent 4 次**：RED、GREEN、关卡②门禁、关卡②审查。修复轮都用 SendMessage 续用，不计次。token：
    - RED 约 234k；
    - GREEN 约 141k；
    - 门禁约 93k；
    - 审查约 131k。
2. **主会话本片没有发生上下文压缩。** 本片开工前那次压缩属于上一片。
3. **独立验收和审查发现、而研发自测没有发现的问题**：
    - 审查：3 个 minor。
        - 256 个 TRB 的上限挡住了普通 guest 的 TD；
        - 有两条规则没有测试覆盖；
        - test 提交的说明没交代 gate 镜像为什么换。
    - 门禁：第一次失败，原因在主会话。准备镜像时没把分支编出的 DM 换进 initramfs，VM2 用的仍是旧 DM。重建镜像后通过。
4. **墙钟时间**：开工到合入约 75 分钟（试行前约 30–60 分钟）。其中门禁跑了两轮，各约 20 分钟。
