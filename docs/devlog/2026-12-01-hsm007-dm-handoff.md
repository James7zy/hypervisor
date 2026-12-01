# HSM-007/通用：io_req 交给用户态 DM

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-hsm007-dm-handoff.md)。

## 做了什么

- `IO_REQ_ATTACH vmid`：以 DM 模式启动消费者。upcall 唤醒的内核线程仍负责“PENDING → PROCESSING”，但把槽放进
  `ready` 位图交给用户态，不自己模拟。
- `IO_REQ_WAIT`：阻塞到有请求，返回 `{slot, dir, addr, size, value}`；消费者停止后返回 `ENODEV`。
- `IO_REQ_COMPLETE`：写回读结果与 COMPLETE，内核线程随后发 `HC_IO_REQ_DONE`（EBUSY 会重试）。
- `IO_REQ_STOP`：还有请求在 `ready`、在 DM 手里或等 DONE 时返回 `EBUSY`。
- 内核模式（`IO_REQ_START`）保留给测试。

## 怎么用（DM 侧最小循环）

```c
unsigned int vmid = 1;
ioctl(fd, HV_HSM_IOCTL_IO_REQ_ATTACH, &vmid);
for (;;) {
    struct hv_hsm_io_req r;
    if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_WAIT, &r) < 0)
        break;                       /* ENODEV：消费者已停止 */
    if (r.dir == HV_HSM_IO_DIR_READ)
        r.value = emulate_read(r.addr, r.size);
    else
        emulate_write(r.addr, r.size, r.value);
    ioctl(fd, HV_HSM_IOCTL_IO_REQ_COMPLETE, &r);
}
```

## 怎么排查

- 用户 VM 卡在 MMIO：看 Service VM 的 `hsm-upcall` 计数涨没涨（没涨是 upcall 问题，见 HSM-007/ARM）；涨了就看
  DM 是否在 `IO_REQ_WAIT` 里、是否对每个请求都 COMPLETE 了（`STOP` 返回 EBUSY 说明还有请求欠着）。
- `IO_REQ_WAIT` 返回 EINVAL：消费者没在 DM 模式（用的是 `IO_REQ_START`）或没启动。
- `IO_REQ_WAIT` / `IO_REQ_COMPLETE` 返回 EPERM（H-245 起）：调用的 fd 不是附着的 DM 的 fd，或要完成的槽不是这个 fd 拿走的。
- DM 崩溃后 VM 卡住：重新启动同一 VM 的 DM 即可，HSM 已把它拿着的请求放回队列（H-245）。

## 为什么这样做

- 形状照 ACRN 的 ioreq client（attach → wait → complete），以后 DM-001 直接按这个写。
- 仍由内核线程发 DONE：EBUSY 重试已经在那里，DM 不用关心目标 vCPU 是否已完成阻塞。
- 位图先进 `in_dm` 再出 `ready`、先置 `done_pending` 再出 `in_dm`：`STOP` 任何时刻都能看到欠着的请求，
  不会在 DM 还要写槽时解除映射。
