# HSM-002（第二片）：VM 生命周期 ioctl

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-hsm002-lifecycle-ioctls.md)，设计见
> [spec](../superpowers/specs/2026-12-02-hsm002-lifecycle-ioctls-design.md)。

## 做了什么

- `VM_CREATE / START / RESET / DESTROY` 四个 ioctl（HSM ABI 1.2），查询字的生命周期与 lifeline 宏。
- 消费者在服务某个 VM 时，对它的 RESET / DESTROY 返回 EBUSY。
- `hsm_test <vm> vmop <op> <target>` 与 `hsm_test 0 lifecycle <target> <entry>`。

## 怎么用

```c
unsigned int vm = 1;
unsigned long long handled;
ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &handled);   /* 先停下 io_req 消费者 */
ioctl(fd, HV_HSM_IOCTL_VM_PAUSE, &vm);           /* 再暂停并等 VM_QUERY 的静默位 */
ioctl(fd, HV_HSM_IOCTL_VM_DESTROY, &vm);
ioctl(fd, HV_HSM_IOCTL_VM_CREATE, &vm);          /* 槽位静态配置 */
/* 经对端 RAM 窗口装载镜像（DM-002） */
ioctl(fd, HV_HSM_IOCTL_VM_START, &vm);
```

## 怎么排查

- RESET / DESTROY 返回 EBUSY：VM 没暂停静默，或 io_req 消费者还在服务它（先 `IO_REQ_STOP`）。
- 返回 ENOSYS：hypervisor 早于 ABI 1.2。
- create 后 start 的 VM 跑飞（真机）：装镜像后没清 D-cache / 作废 I-cache。

## 为什么这样做

- 只在 hypervisor 里保存状态：HSM 不再维护一份可能失步的 VM 对象；用一个检查守住 io_req 与生命周期的交界。
