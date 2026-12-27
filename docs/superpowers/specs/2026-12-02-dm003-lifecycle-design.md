# DM-003：DM 驱动 VM 生命周期，处理 guest 的关机与重启 —— 设计

> 2026-12-02。Linear [H-131](https://linear.app/jamestam/issue/H-131)（批次 DM-Core 动态部分）。决定见
> [ADR-0040](../../adr/0040-vm-events-to-the-device-model.md)（关卡①评审 approve with changes，已并入）。票面验收写 “VM1”，本工程 DM 拉起的是 VM2（ADR-0038），按 VM2 验收。

## 改动

| 位置 | 内容 |
|---|---|
| `guest/hsm/hsm_uapi.h`、`hsm.c` | `HV_HSM_IOCTL_SETUP_VM_EVENT_FD`（`'H'` 23，`struct hv_hsm_vm_event_fd {vmid, fd}`）；每 vmid 一项 `{eventfd_ctx, 基线序号, 登记的 file}`，`event_lock`（spinlock 保护表，work 在锁外 signal 前取引用）；ISR 有登记时 `schedule_work`；work 查询并 signal；`release` 注销该 fd 的登记；卸载 `free_irq` → `cancel_work_sync` → 释放；`.poll` 在 `dm_wq` 上等 |
| `devicemodel/core/vmmapi.c`、`include/vmmapi.h` | `vm_reset`、`vm_setup_event_fd`（各一次 ioctl） |
| `devicemodel/core/dm.c`、`include/dm.h` | `dm_run(ctx, st, stop, evfd)`：屏蔽 SIGTERM/SIGINT、`ppoll`、HSM fd 可读才 `WAIT`；eventfd 可读 → 读空、撤消费者、返回 `DM_VM_EVENT`；撤消费者的计数累加进 `hsm_handled` |
| `devicemodel/hw/virtio_mmio.c`、`include/virtio_mmio.h` | 已注册设备的小表与 `virtio_mmio_reset_all()`（每个回到 status 0，走已有的复位路径） |
| `devicemodel/core/launch.c`、`include/launch.h` | `launch_boot` 变成循环（见下）；无设备时 `ppoll` 只等 eventfd；登记在 create 之后、第一次 START 之前；每次 START 前读空 eventfd、重取基线 |
| `devicemodel/core/main.c` | 静态 VM 路径的 `dm_run` 传 `evfd = -1` |
| `tests/run_linux_xvm_test.py` | VM2 步骤：shell 里 `reboot -f` → 等第二次 `vm2 interactive shell` → 再检查 `/proc/cmdline` 与 hvc0 回显（设备在复位后仍能用）；然后 `poweroff -f` → VM0 里 `wait` DM 返回 0；DM 的输出依次为 created、started、reset by the guest、started、powered off、destroyed、hvc0 计数、stopped（handled = hsm） |

> 2026-12-26 补：注册现在还会随 VM 的 DESTROY 结束（不管谁销毁的），结束时通知持有者一次；DM 被唤醒后先注销再重新注册，以此判断 VM 是否已被别人销毁；注册被拒时 DM 不再启动。见 [VM 被别的进程销毁之后](2026-12-26-vm-event-after-destroy.md)。

不加 `hsm_test` 子命令：gate 的 DM 路径端到端覆盖 ioctl 与 `.poll`；重复登记 `EBUSY`、非登记者注销、`release` 注销只经审查
（内核模块没有 host 测试）。

## 状态与停止原因

```mermaid
stateDiagram-v2
    [*] --> 装载: create + SET_MEMSEG + 登记 eventfd
    装载 --> 运行: 读空 eventfd、取基线 → 附着（有设备）→ START
    运行 --> 销毁: SIGTERM / SIGINT
    运行 --> 销毁: 事件 GUEST_OFF（打印 powered off）
    运行 --> 复位: 事件 GUEST_RESET（打印 reset by the guest）
    复位 --> 装载: 撤消费者 → 暂停静默 → VM_RESET → 设备复位（不 create、不 SET_MEMSEG）
    销毁 --> [*]: 撤消费者 → 暂停静默 → DESTROY
```

- 事件与信号同时到：信号优先（销毁）。
- 复位后重新装载时 `irqs` 表不变（设备与线不变），DTB 照旧带节点。

## 验收

- Linux gate ×3：上表 VM2 步骤；之后 launch test 照旧（槽位在关机销毁后复用）。
- host：`make host-test` 照旧（DM 的新代码都依赖 HSM，host 侧没有假 HSM；纯逻辑只有“按原因分支”，过小不单测）。
- `make test`：不受影响（只改 HSM 与 DM）。

## 时间盒

1.5 天。
