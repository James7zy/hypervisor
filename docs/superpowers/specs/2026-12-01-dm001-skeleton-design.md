# DM-001：DM 进程骨架与 vmmapi 封装（附着静态 VM1）

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-112](https://linear.app/jamestam/issue/H-112)，批次 DM-Core（静态部分，时间盒至 2027-01-03）。
> 依赖已合入的 HSM-007/通用（DM 模式 ATTACH/WAIT/COMPLETE）、XL-005（ABI v1，ADR-0035）、LICENSE（ADR-0031）。
> 策略见 [ADR-0024](../../adr/0024-device-model-reuse-acrn-contract.md)：DM shell 自写，契约对齐 ACRN。

## 问题

`devicemodel/` 是空的。HSM 已能把 io_req 交给用户态（`hsm_test 0 dm` 是测试替身），但没有真正的 DM 进程：
没有 vmmapi 封装、没有主循环、没有构建目标。DM-010（MMIO 注册表）、DM-006（virtio）都要挂在它上面。

## 设计（本片）

- **布局**（照 ACRN `devicemodel/`）：
  - `devicemodel/include/vmmapi.h`、`devicemodel/core/vmmapi.c`：vmmapi，HSM ioctl 的外观（Facade），
    只有这一个文件调 `ioctl`。函数名取 ACRN 的语义：`vm_open`（打开 `/dev/acrn_hsm` 并检查 ABI major
    = 1）、`vm_attach_ioreq_client`、`vm_wait_ioreq`、`vm_notify_request_done`、`vm_destroy_ioreq_client`
    （STOP，EBUSY 有界重试）、`vm_close`。
  - `devicemodel/include/dm.h`、`devicemodel/core/dm.c`：主循环 `dm_run(ctx, st, stop)`——等请求 →
    `dm_emulate_mmio(ctx, req)` → 交还。`*stop` 置位后由它自己 STOP；STOP 说还欠请求（EBUSY）就继续
    服务再 STOP，保证不留阻塞的 vCPU。COMPLETE 被信号打断（EINTR，HSM 尚未接手）就重试。消费者被别处
    停止（ENODEV）返回 `DM_STOPPED_ELSEWHERE`。
  - `devicemodel/core/main.c`：参数 `--vmid N`（十进制）；SIGINT/SIGTERM 处理只置 `stop` 标志（不带
    SA_RESTART，让阻塞的 WAIT 返回 EINTR）；退出时打印 DM 自己的计数与 HSM 的计数。
- **未命中语义**：本片还没有设备注册表，`dm_emulate_mmio()` 对所有访问按“总线上没有设备”处理：读返回
  按访问宽度截断的全 1，写丢弃；每次未命中打一行 `dm: vm1 unhandled read|write 0x… size N`。DM-010 把
  `dm_emulate_mmio()` 换成注册表查找，未命中仍走这条路径。
- **构建**：`make dm`（交叉编译、静态链接，产物 `build/dm/hyper-dm`），不依赖内核树；`hsm_uapi.h` 经
  `-Iguest/hsm` 引入，DM 不复制 ABI 定义。
- **host 测试**：`tests/host/dm_test.c` 链接 `dm.c` 与一个脚本化的假 vmmapi，断言：读值按宽度截断
  （1/2/3/4/8 字节）、写原样交还、计数；信号落在等待内外都能停下；停止时还欠的请求先服务再停；
  COMPLETE 被打断只重试一次；被别处停止时不再 STOP；其他错误上抛。
- **Linux gate**：initramfs 加入 `/hyper-dm`。VM0 后台起 `hyper-dm --vmid 1`；VM1 跑一次 IO 探测
  （一读一写，读到的不是测试魔数所以探测返回 EIO——证明 VM1 已从阻塞中恢复）；然后 `kill -TERM`，
  断言 DM 输出恰好四行：`attached, ABI 1.0`、两行未命中（读、写，地址 `0x9010000`、宽度 4）、
  `stopped, io_req 2 unhandled 2 hsm 2`（DM 与 HSM 的计数互证）。
- 选用模式：vmmapi = Facade（照 ACRN）；主循环与模拟分开，`dm_emulate_mmio()` 是 DM-010 注册表
  （区间 → 回调表）的接入点。没有引入新的抽象层。

```mermaid
sequenceDiagram
    participant G as VM1（guest）
    participant H as hypervisor
    participant K as HSM（VM0 内核）
    participant D as hyper-dm（VM0 用户态）
    D->>K: vm_open（VERSION，major 1）
    D->>K: vm_attach_ioreq_client(vmid 1)
    G->>H: MMIO 读 0x9010000
    H->>K: io_req + upcall
    K-->>D: vm_wait_ioreq 返回请求
    D->>D: dm_emulate_mmio：未命中，读 = 全 1
    D->>K: vm_notify_request_done
    K->>H: HC_IO_REQ_DONE
    H-->>G: 恢复，读到 0xffffffff
    Note over D: SIGTERM → WAIT 返回 EINTR → vm_destroy_ioreq_client → 退出
```

```mermaid
classDiagram
    class main {
        +参数 --vmid
        +信号处理
    }
    class dm {
        +dm_run(ctx, st, stop)
        +dm_emulate_mmio(ctx, req)
    }
    class vmmapi {
        +vm_open() / vm_close()
        +vm_attach_ioreq_client()
        +vm_wait_ioreq()
        +vm_notify_request_done()
        +vm_destroy_ioreq_client()
    }
    class HSM["/dev/acrn_hsm（ioctl）"]
    main --> dm
    main --> vmmapi
    dm --> vmmapi
    vmmapi --> HSM
```

## 不做

- 设备注册表与分发（DM-010）、virtio（DM-006/007）。
- 配置文件：本片只有 `--vmid`；其余参数随用到它的票加。
- 创建 / 销毁 VM（DM-003）、内存映射（DM-004）。
- 多线程 / 每 vCPU 一个 I/O 线程：一个线程顺序处理，够静态 VM1 用；触发条件是 virtio-blk 的延迟。
- 未命中日志限速：本片只有测试流量；guest 可借此刷日志，DM-010 接真实设备时一并处理。
- 信号落在“检查 stop”与进入 WAIT 之间的窄窗口：要等下一个请求或下一个信号才被看到（代码处 `ponytail:`）；
  DM 有更多事件源时改 signalfd / ppoll。
- DM 持有请求时崩溃会让该 vCPU 一直阻塞（HSM 的已知缺口，`hsm.c` 的 `ponytail:`，DM-010 清单）。

## 验收

- `make host-test` 含 `dm_test` 并全绿。
- `make test-linux`：DM 附着 VM1，收到 VM1 的两条 io_req（日志与计数），VM1 恢复，DM 收到 SIGTERM 后正常停止。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿。
