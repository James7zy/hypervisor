# HV-025a：io_req 共享页布局与 slot 状态机

> **Status:** 设计（关卡①）。日期 2026-11-27。范围锁：单切片、一个会话。
> Linear [H-147](https://linear.app/jamestam/issue/H-147/hv-025-io-req-共享页与-slot-状态机)。
> 本片只交付 **数据模型 + 状态机 + host 测试**；设备转发（HV-023b）与 guest 可见
> 映射/通知（HV-025b）不在本片。

## 背景与事实

H-149 的剩余能力是把未命中设备区的 MMIO 变成 Service VM 能处理的请求。ACRN 的契约是
每 VM 一张 4 KB 共享页、每 vCPU 一个 256 B 对齐 slot：

- 页内 16 个 slot（`ACRN_IO_REQUEST_MAX`），每个 256 B；
- 字段偏移：`type` 0、`completion_polling` 4、`reqs`（MMIO 请求）64、
  `kernel_handled` 132、`processed`（状态）136；
- 状态值沿用 ACRN：`PENDING=0`、`COMPLETE=1`、`PROCESSING=2`、`FREE=3`；
- 方向：`READ=0`、`WRITE=1`；类型只保留 `MMIO=1`，删 PIO；
- `completion_polling` 提示 hypervisor 轮询完成；`kernel_handled` 是 Service VM
  内核模块的快速路径标记。

ADR-0024 已定“DM 契约对齐 ACRN”，所以布局与常量不另造。本片先把这份契约变成
hypervisor 侧的纯逻辑模块，后续切片才能安全地接 MMIO 转发与唤醒。

## 目标

1. 在 `hypervisor/include/io_req.h` 定义 ACRN 兼容的页/slot/请求布局与常量，用
   `_Static_assert` 钉住字段偏移与大小（guest 可见 ABI，偏移错了以后无法兼容）。
2. 在 `hypervisor/common/io/io_req.c` 实现 hypervisor 侧状态机：
   - `io_req_page_init`：所有 slot 置 `FREE`；
   - `io_req_publish`：仅当该 slot 为 `FREE` 时填充请求并 release-store `PENDING`；
   - `io_req_state`：acquire-load 状态；
   - `io_req_value` / `io_req_kernel_handled`：`COMPLETE` 后读取结果；
   - `io_req_release`：消费完成，release-store `FREE`。
3. slot 索引 = vCPU 索引，越界返回 NULL。
4. host 测试覆盖布局、状态迁移、slot 耗尽、轮询与释放。

## 非目标

- 不把页映射进任何 guest，不定义 GPA/hypercall；不分配共享内存。
- 不实现完成通知/唤醒（IRQ、event channel、调度器 block/wake）；`completion_polling`
  只作为字段保留，等待策略由调用方决定。
- 不实现 MMIO 转发（HV-023b）、Service VM 访问用户 VM 的页、PIO/PCI 配置类型。
- 不加锁：每个 slot 只由对应 vCPU 发布，handler 侧由 Service VM 协议串行化；
  共享页本身是跨 VM 通信边界，原子性靠 acquire/release，不靠 hypervisor 锁。

## 状态机

```mermaid
stateDiagram-v2
    [*] --> FREE
    FREE --> PENDING: io_req_publish<br/>（vCPU 填字段，release）
    PENDING --> PROCESSING: handler 取走
    PROCESSING --> COMPLETE: handler 写结果，release
    COMPLETE --> FREE: io_req_release<br/>（vCPU 读结果后 release）
    PENDING --> FREE: 超时/取消（调用方决定，本片不实现）
```

发布顺序不变量：**先填 `type/completion_polling/reqs`，最后 release-store
`processed=PENDING`**；handler 必须 acquire-load 到 `PENDING` 后才能读字段。完成同理：
handler 先写 `value`/`kernel_handled`，再 release-store `COMPLETE`；hypervisor
acquire-load 到 `COMPLETE` 后才能读结果。

## 接口

```c
/* include/io_req.h */
#define ACRN_IO_REQUEST_MAX 16U

struct acrn_mmio_request {
    u32 direction;      /* 0 read, 1 write */
    u32 reserved;
    u64 address;        /* fault IPA */
    u64 size;           /* bytes */
    u64 value;          /* read result / write source */
};

struct acrn_io_request {
    u32 type;               /* ACRN_IOREQ_TYPE_MMIO */
    u32 completion_polling;
    u32 reserved0[14];
    union { struct acrn_mmio_request mmio; u64 data[8]; } reqs;  /* offset 64 */
    u32 reserved1;          /* 128 */
    s32 kernel_handled;     /* 132 */
    u32 processed;          /* 136: PENDING/COMPLETE/PROCESSING/FREE */
} __aligned(256);

struct io_req_page { struct acrn_io_request slot[ACRN_IO_REQUEST_MAX]; }
    __aligned(4096);

void io_req_page_init(struct io_req_page *page);
struct acrn_io_request *io_req_publish(struct io_req_page *page, u32 vcpu_idx,
                                       const struct acrn_mmio_request *req,
                                       u32 completion_polling);
u32 io_req_state(const struct acrn_io_request *slot);
u64 io_req_value(const struct acrn_io_request *slot);
bool io_req_kernel_handled(const struct acrn_io_request *slot);
void io_req_release(struct acrn_io_request *slot);
```

`io_req_publish` 返回 NULL：`vcpu_idx >= 16` 或该 slot 不是 `FREE`。它不覆盖未完成的
请求（错误由调用方处理，不静默丢弃）。

## 验证（Delivery Loop 分级 TDD）

- **Host RED→GREEN**：先提交 `tests/host/io_req_test.c` + 桩实现（RED：状态/字段
  不符），再实现（GREEN）。覆盖：
  - `offsetof`/`sizeof` 静态断言（type 0、completion_polling 4、reqs 64、
    kernel_handled 132、processed 136、slot 256、page 4096）；
  - 初始化全 `FREE`；
  - 发布填字段并置 `PENDING`；非 `FREE` 再发布返回 NULL；越界索引 NULL；
  - 模拟 handler 迁移 `PROCESSING`→`COMPLETE`，读回 `value`/`kernel_handled`；
  - `io_req_release` 后回到 `FREE` 且可再次发布；
  - 16 个 slot 逐一发布/释放，确认互不干扰；
  - 常量值（状态/方向/类型）锁定。
- **QEMU**：本片没有 guest 可见效果，不新增场景；`make test` / `make test-linux`
  回归保持 green。
- 独立复核：布局偏移、状态所有权、acquire/release 顺序、错误路径。

## 风险与已知缺口

- 布局一旦有 guest 消费者就不能改；静态断言是唯一防线。
- host 测试是单线程，acquire/release 的并发正确性靠代码审查与后续 QEMU/HSM
  场景，不靠压力测试。
- `completion_polling` 与 `kernel_handled` 本片只存字段，不产生行为；等 HV-023b
  与 HSM/DM 接入后才有效。
- 页面映射、GPA 暴露、通知与唤醒均未做，H-147 本片后保持 In Progress。
