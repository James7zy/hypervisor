# DM-006/通用：virtio 核心（virtqueue、feature 协商、后端与传输层接口）

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-230](https://linear.app/jamestam/issue/H-230)（父票 DM-006 / H-153），批次 DM-Core（静态部分）。
> 依赖 DM-010（已合入）。策略：[ADR-0024](../../adr/0024-device-model-reuse-acrn-contract.md)——vendor ACRN 的
> virtio 代码；[ADR-0011](../../adr/0011-virtio-mmio-v2-modern-only.md)：ARM 只做 virtio-mmio v2（modern-only）。

## 问题

DM 还没有 virtio。设备后端（console / blk / net）要对接一层与传输无关的核心；ARM 走 virtio-mmio
（DM-006/ARM），x86 以后走 virtio-pci。ACRN 的 `virtio.c`（2088 行）把核心和 PCI 传输写在一起，
整文件 vendor 过来会带进 PCI 能力表、BAR、MSI-X。

## 设计（本片）

- **vendor 的部分**：ACRN `devicemodel/hw/pci/virtio/virtio.c`（upstream `14d244b99`）里与传输无关的
  split ring 处理——`_vq_record`、`vq_getchain`、`vq_retchain`、`vq_relchain`、`vq_endchains`——放进
  `third_party/acrn/devicemodel/virtio_vq.c`，保留原版权头，文件头写明来源 commit 与改动；登记进 `NOTICE`。
  改动只有：
  1. guest 内存经 `paddr_guest2host(base->ctx, …)`（原来经 `base->dev->vmctx`）。
  2. **arm64 内存序**：ACRN 依赖 x86 的 TSO。`vq_getchain` 读 `avail->idx` 后加 acquire；`vq_relchain`
     写 used 元素后、发布 `used->idx` 前加 release；`vq_endchains` 用 `atomic_thread_fence(seq_cst)`。
  3. feature 位改 64 位（`VIRTIO_F_VERSION_1` 是第 32 位）。
  4. `pr_err` 换成 `fprintf(stderr)`。
  5. **每个 guest 描述符只读一次**（关卡② M1）：先拷进局部变量再校验、再使用。上游在校验映射之后又读一次
     `len`，guest 另一个 vCPU 改写描述符就能让 DM 读写校验范围之外的内存；这里是信任边界。
- **自写的部分**（`devicemodel/include/virtio.h`、`devicemodel/core/virtio.c`），名字与结构照 ACRN，去掉 PCI：
  - `struct virtio_ops`（后端提供）：`name`、`nvq`、`cfgsize`、`reset`、`qnotify`、`cfgread`、`cfgwrite`、
    `apply_features`、`set_status`——与 ACRN 同名同义。
  - `struct virtio_transport`（传输层提供）：`notify(base, vq)` 给 guest 发队列中断。ACRN 里是 `vq_interrupt`
    直接拉 PCI 中断；这里交给传输层（Bridge：后端与传输各自变化）。配置变更通知、`config_generation` 等
    没有使用者，不预留（关卡② m6），第一个需要的后端再加。
  - `struct virtio_base`：`vops`、`transport`、`ctx`、`queues`、`device_caps`（64 位）、`negotiated_caps`、
    `status`、`isr`。后端把它放在自己结构体的开头（与 ACRN 相同的“派生类”约定）。
  - `struct virtio_vq_info`：`qsize`、`num`、`enabled`、`last_avail`、`save_used`、三段 GPA（desc/avail/used，
    modern 布局，各自独立）和映射后的指针。
  - `virtio_linkup()`、`virtio_reset_dev()`；`virtio_set_status()`：写 0 = 复位，顺序照 ACRN——调后端的
    `reset`，由后端调 `virtio_reset_dev()`（关卡② m4：反过来会让 vendor 的后端无限递归）；置 FEATURES_OK
    时检查驱动选的 feature 是设备提供的子集、且含 `VERSION_1`，否则不置位（驱动读回发现失败，virtio 1.x
    规定）；FEATURES_OK 之后再写 feature 被忽略；`virtio_vq_enable()`：先把队列置为未启用，三段 GPA 经
    `paddr_guest2host` 映射，失败返回错误、队列保持未启用（关卡② M2）；
    `vq_interrupt()`：置 `isr` 的队列位并调 `transport->notify`。
- **guest 内存**：`vmmapi.h` 声明 ACRN 同名的 `paddr_guest2host(ctx, gpa, len)`。真正的映射要等
  [H-246](https://linear.app/jamestam/issue/H-246)（XL-017：Service VM 访问静态 VM1 的 RAM）；在那之前
  `vmmapi.c` 的实现返回 NULL（`ponytail:` 注释），`virtio_vq_enable` 因此失败、设备不可用但不崩溃。
- 选用模式：后端 `virtio_ops` 是 Strategy（照 ACRN）；`virtio_transport` 把“发中断”从核心里拆给传输层
  （Bridge）；`virtio_base` 放在后端结构体开头（ACRN 的 C 继承约定）。没有另加抽象。

```mermaid
classDiagram
    class virtio_base {
        +virtio_ops *vops
        +virtio_transport *transport
        +vmctx *ctx
        +virtio_vq_info *queues
        +u64 device_caps
        +u64 negotiated_caps
        +u8 status
        +u8 isr
    }
    class virtio_ops {
        <<后端：console/blk/net>>
        +reset() qnotify() cfgread() cfgwrite()
        +apply_features() set_status()
    }
    class virtio_transport {
        <<传输：virtio-mmio / 以后 virtio-pci>>
        +notify(base, vq)
        +config_changed(base)
    }
    class virtio_vq_info {
        +qsize num enabled
        +desc/avail/used GPA 与映射
        +last_avail save_used
    }
    class virtio_vq {
        <<vendor 自 ACRN>>
        +vq_getchain() vq_retchain()
        +vq_relchain() vq_endchains()
    }
    virtio_base --> virtio_ops
    virtio_base --> virtio_transport
    virtio_base "1" o-- "nvq" virtio_vq_info
    virtio_vq ..> virtio_vq_info
    virtio_vq ..> virtio_transport : vq_interrupt
```

```mermaid
sequenceDiagram
    participant G as guest 驱动
    participant T as 传输层（DM-006/ARM）
    participant C as virtio 核心
    participant B as 后端
    G->>T: 写 status / features / 队列地址
    T->>C: virtio_set_status / virtio_vq_enable
    G->>T: QueueNotify(n)
    T->>B: vops->qnotify(base, vq)
    B->>C: vq_getchain → iov
    B->>C: vq_relchain(idx, len)
    B->>C: vq_endchains
    C->>T: transport->notify(base, vq)
    T-->>G: 中断
```

## 不做

- 传输层本身（virtio-mmio 寄存器：DM-006/ARM；virtio-pci：AMD-DM）。具体后端（DM-007/008/009）。
- packed ring、legacy 接口、`VIRTIO_F_NOTIFY_ON_EMPTY` 之外的老特性；ACRN 的 iothread / 轮询模式 / vhost。
- 真正的 `paddr_guest2host`（H-246）。
- 每队列锁：DM 单线程；加 I/O 线程时补（ACRN 的 `vq->mtx`）。
- **交给 DM-006/ARM 的清单**（关卡② m5、m7）：每队列的最大长度（QueueNumMax）由传输层提供并校验驱动写的
  QueueNum；队列只在 DRIVER_OK 之后使用、通知；上游留下的宽松处——INDIRECT 按 `device_caps` 而不是
  `negotiated_caps` 判断、同时带 INDIRECT 与 NEXT 的描述符被接受、出错路径吃掉了队头（后端应置
  NEEDS_RESET 或停用该队列）——在 DM-007 写后端时一并处理。

## 验收

- host `virtio_test`（假 guest 内存）：
  - feature 协商：驱动选子集 → FEATURES_OK 成立；选了设备没提供的位或缺 `VERSION_1` → FEATURES_OK 不成立；
    写 status 0 复位（队列、feature、isr 清零，后端 `reset` 被调）。
  - virtqueue：单描述符、`NEXT` 链、间接描述符（设备未提供 INDIRECT 时拒绝）、描述符下标越界 / 环过长 /
    映射失败返回 -1；`vq_relchain` 写 used 环、`vq_endchains` 按 `NO_INTERRUPT` 与 `EVENT_IDX` 决定是否通知
    传输层；`vq_retchain` 回退。
  - `virtio_vq_enable`：映射失败时队列不启用。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿（本片不改 gate 步骤；DM 二进制带上新代码）。
