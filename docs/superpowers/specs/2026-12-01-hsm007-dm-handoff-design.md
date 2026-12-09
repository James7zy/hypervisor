# HSM-007/通用：io_req 交给用户态 DM

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-221](https://linear.app/jamestam/issue/H-221)（父票 HSM-007 / H-148），批次 HSM-Core（至 2026-12-21）。
> 前置：HSM-007/ARM（upcall 中断，`64cf2a8`）。

## 问题

HSM 收到 upcall 后由内核线程自己模拟测试设备（`hsm_io_handle`），用户态 DM 没有入口；ACRN 的 DM 用
ioctl 取请求、写完成（`ACRN_IOCTL_ATTACH_IOREQ_CLIENT` / `NOTIFY_REQUEST_FINISH`）。

## 设计（本片）

- **两种消费模式，同一个内核线程**：
  - 内核模式（`IO_REQ_START`，已有）：线程自己处理，只留给测试；
  - DM 模式（新 `IO_REQ_ATTACH vmid`）：线程发现 PENDING 槽 → 标 PROCESSING → 放进 `ready` 位图并唤醒
    DM；不自己处理。
- **新 ioctl**（`hsm_uapi.h`）：
  - `IO_REQ_WAIT` → `struct hv_hsm_io_req {slot, dir, addr, size, value}`：阻塞到 `ready` 非空（可被信号
    打断），取最低位的槽，移进 `in_dm` 位图；消费者停止时返回 `-ENODEV`。
  - `IO_REQ_COMPLETE {slot, value}`：槽必须在 `in_dm` 里；读请求写回 value，写 COMPLETE，置
    `done_pending`，再唤醒内核线程发 `HC_IO_REQ_DONE`（沿用它的 EBUSY 重试）。
- **停止**：`IO_REQ_STOP` 在 `ready` 或 `in_dm` 非空时返回 `-EBUSY`（有 vCPU 还在等），否则停线程、
  唤醒所有 WAIT（返回 `-ENODEV`）。
- **测试工具**：`hsm_test 0 dm N`（DM 模式模拟测试设备，处理 N 个请求后 STOP，打印处理数）；
  `hsm_test 1 rtt N`（VM1 做 N 次探测，每次一读一写两个请求，打印平均往返微秒数）。
- 选用模式：沿用 ACRN 的 ioreq client “attach → wait → complete” 形状；不新建字符设备，仍是
  `/dev/acrn_hsm` 上的 ioctl。放弃 `read()`/`poll()` 接口（多一套文件语义，DM-001 用 ioctl 已足够）。

```mermaid
sequenceDiagram
    participant U as 用户 VM vCPU
    participant H as EL2
    participant K as HSM 内核线程
    participant D as 用户态 DM（hsm_test 0 dm）
    U->>H: MMIO → io_req PENDING，vCPU 阻塞
    H->>K: upcall 中断
    K->>K: PENDING → PROCESSING，ready |= slot
    K-->>D: wake（IO_REQ_WAIT 返回请求）
    D->>D: 模拟设备
    D->>K: IO_REQ_COMPLETE(slot, value)：COMPLETE + done_pending
    K->>H: HC_IO_REQ_DONE（EBUSY 重试）
    H->>U: vCPU 唤醒
```

## 不做

- 多 DM 客户端 / 按地址范围分发（DM-010 的 MMIO 注册表）；ioeventfd（HSM-010）。
- 请求超时；**DM 崩溃或任何持有 fd 的进程乱发 COMPLETE**（关卡②评审；**2026-12-02 已由 H-245 解决**，见
  [DM 崩溃恢复设计](2026-12-02-hsm007b-dm-recovery-design.md)）：槽不记录属主、`release()` 不回收，
  DM 拿着请求死掉时该 vCPU 一直阻塞、STOP 一直 `-EBUSY`。代码 `ponytail:` 注释写明，触发条件：DM-001
  跑真正的设备模型时按文件记录属主并在 `release()` 里把槽放回 `ready`。COMPLETE 在消费者锁下执行，同一槽的
  重复 COMPLETE 与 STOP 的解除映射都已串行化。

## 验收

- Linux gate：内核模式的 “handled 2” 不变；随后 VM0 后台跑 `hsm_test 0 dm 16`，VM1 跑 `hsm_test 1 rtt 8`
  （16 个请求），VM0 输出 `HSM: vm0 dm handled 16`；往返时延写进报告（QEMU TCG 参考值，是“每请求墙钟时间”，
  含 ioremap/iounmap 与 ioctl，属上界）。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿。
