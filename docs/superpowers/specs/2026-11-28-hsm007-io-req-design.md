# HSM-007a：io_req 轮询、内核态分发与完成

> **Status:** 设计（关卡①）。日期 2026-11-28。范围锁：单切片、一个会话。
> Linear [H-148](https://linear.app/jamestam/issue/H-148/hsm-007-io_req-轮询与分发)。
> 前置：HV-023b（转发/阻塞/唤醒）、HV-025b（共享页映射）、HSM-001/002（模块与
> ioctl）已合入。

## 背景与事实

用户 VM 的未注册 MMIO 已由 EL2 发布到它的 io_req 页并阻塞 vCPU；Service VM 的
`vm[0]` 侧映射在 `BOARD_IO_REQ_IPA + id*4K`（VM1 = `0x09101000`），
`HC_IO_REQ_PAGE(1)` 返回该 IPA，`HC_IO_REQ_DONE(1, vcpu)` 完成并唤醒。
HSM 模块已有 misc 设备与 version/query/pause/resume ioctl。

guest 内核 `CONFIG_DEVMEM` 未开，用户态 `/dev/mem` 不可用；本片用 HSM 模块自己的
probe ioctl 让 user VM 触发一次真实转发（内核态 `ioremap` + `readl`/`writel`）。

## 目标

1. **HSM 消费者（Service VM，vm0）**：
   - `HV_HSM_IOCTL_IO_REQ_START`（`unsigned int vmid`）：`HC_IO_REQ_PAGE(vmid)`
     取 IPA，`memremap(ipa, 4K, MEMREMAP_WB)`，启动 kthread；
   - kthread 轮询该 VM 的 16 个 slot：`PENDING → PROCESSING → COMPLETE`，用固定的
     “magic 设备”协议处理；写 `value`/`COMPLETE` 后 `HC_IO_REQ_DONE(vmid, slot)`。
     DONE 的 `HC_EBUSY` 不放弃：每个 poll 轮对“已完成未 ack”的 slot 重试，直到
     `HC_OK` 或 kthread 被 stop；`handled++` 只在 `HC_OK` 后发生。目标已不可达
     （ENODEV/EINVAL）时不重试，丢弃该位并告警——否则模块无法停止（已记录的
     故意偏离）；
   - `HV_HSM_IOCTL_IO_REQ_STOP`：在互斥锁下先 `kthread_stop`，若仍有未 ack 的
     DONE 则重启消费者线程并返回 `-EBUSY` 且不 unmap（vCPU 仍阻塞，不能丢页；
     没有线程就没人能重试 DONE，故必须重启）；全部 ack 后
     `memunmap`，返回 handled 计数。
2. **Probe（user VM，vm1）**：`HV_HSM_IOCTL_IO_PROBE`：`ioremap(0x09010000, 4)`，
   `readl`（期望 magic）、`writel`（magic），返回读值；访问触发 Stage-2 fault →
   EL2 转发 → HSM 完成 → vCPU 唤醒，`readl` 返回 magic。
3. **Linux gate**：VM0 启动消费者；VM1 probe 读/写；VM0 stop 并断言 handled == 2；
   每个 VM 的 `/hsm_test` 输出精确块。

## 非目标

- 不做用户态 DM、completion_polling、kernel_handled 快路径、真实设备注册表。
- 不做超时/取消；handler 永远完成（否则 vCPU 永远阻塞，gate 超时）。
- 不支持多个目标 VM/多个消费者；一次一个 target。
- ISV=0/pair 转发仍不在 hypervisor 范围（HV-023b 已知缺口）。

## 共享页布局（guest 侧副本）

按 `hypervisor/include/io_req.h` 的 ACRN 布局，模块内定义并 `_Static_assert`：

| 字段 | 偏移 |
|---|---|
| slot 大小 | 256 |
| `type` | 0 |
| `reqs.mmio.direction` | 64 |
| `reqs.mmio.address` | 72 |
| `reqs.mmio.size` | 80 |
| `reqs.mmio.value` | 88 |
| `kernel_handled` | 132 |
| `processed` | 136 |

状态：`PENDING=0`、`COMPLETE=1`、`PROCESSING=2`、`FREE=3`。
读写用 `readl`/`writel` + `wmb`；acquire/release 语义由 orderly I/O accessor
与屏障提供。

## Magic 设备协议（测试用）

地址 `0x09010000`、宽度 4：

- READ：`value = 0xCAFEF00D`；
- WRITE：校验 `value == 0xA5A5C3C3`（不匹配打印内核警告但仍 COMPLETE，避免
  永久阻塞）；
- 其它地址/宽度：仍 COMPLETE（避免阻塞），打印警告。

## 并发、串行化与阻塞

- 一个 `struct mutex` 保护 START/STOP/exit：START 在未运行时映射+建 kthread；
  STOP 在运行时停 kthread、检查未 ack 的 DONE、再 unmap；`__exit` 同锁并停
  kthread。防止双重 START、STOP/START 竞态与 unmap 后 kthread 访问。
- kthread 每轮 `msleep(1)`；`PROCESSING` 先于处理写入。
- DONE 的 `HC_EBUSY`（发布先于目标 BLOCK_IO CAS）以**可续状态**重试：处理完的
  slot 标 `done_pending`，每轮对它们调 DONE；`HC_OK` 后清位并 `handled++`；
  stop 时若仍 pending，STOP 返回 `-EBUSY`。EBUSY 之间 `usleep_range(1000,2000)`，
  让共享 pCPU 上的目标 vCPU 完成 CAS。
- 目标 vCPU 的 block/wake 由 HV-023b 已实现；本片只消费。

## UAPI 增量

```c
#define HV_HSM_IOCTL_IO_REQ_START _IOW('H', 4, unsigned int)  /* target vmid */
#define HV_HSM_IOCTL_IO_REQ_STOP  _IOR('H', 5, unsigned long)  /* 出参 handled */
#define HV_HSM_IOCTL_IO_PROBE     _IOR('H', 6, unsigned int)   /* 出参 version */

#define HV_HSM_HC_IO_REQ_PAGE 0x87000200U
#define HV_HSM_HC_IO_REQ_DONE 0x87000201U
#define HV_HSM_IO_TEST_IPA    0x09010000ULL
#define HV_HSM_IO_READ_MAGIC  0xCAFEF00DU
#define HV_HSM_IO_WRITE_MAGIC 0xA5A5C3C3U
```

## 测试与 gate

`hsm_test <vm> [stop]`：

- VM0 block 增加 `HSM: vm0 io_req start`；
- VM1 block 增加 `HSM: vm1 io_req read ok` / `HSM: vm1 io_req write ok`
  （read 值在测试内部校验 magic）；
- gate 在 VM1 之后聚焦 VM0，跑 `/hsm_test 0 stop`，断言
  `HSM: vm0 io_req handled 2`。

## 验证

- `make hsm`；`memremap`/probe 在 gate 中真实运行；
- 重建 initramfs（替换 `.ko`/`hsm_test`），pin 第 2 行；
- `make test-linux` exit 0：两个 VM 的精确块 + stop handled 2；
- 负路径：START 两次第二次 `EBUSY`、STOP 未启动 `EINVAL`、VM1 START `EPERM`
  （`HC_IO_REQ_PAGE` 是 Service-only）。
- gate 在 stop 之后必须 `focus(1)` 再 `poweroff -f`；否则会把 Service VM 关机，
  `topology(stopped=True)` 失败。

## 风险与已知缺口

- `memremap(MEMREMAP_WB)` 在 arm64 走 `ioremap_cache` → `PROT_NORMAL`；页面
  IPA `0x09101000` 不在 guest memblock（0x40000000–0x50000000），不会触发
  RAM 的 `WARN_ON`，属性与 Stage-2 `S2_ATTR_NORMAL_WB` 一致。**不要**回退到
  Device `ioremap`：Stage-1 Device + Stage-2 Normal 的缓存属性不匹配，可能丢
  PENDING/COMPLETE 握手；真失败时应改页面位置，而不是降属性。
- kthread 在 VM0 vCPU 上运行；与目标 VM1 共享 pCPU，DONE 重试必须 sleep，否则
  目标无法完成 CAS（死锁）。
- handler 必须保证 COMPLETE，任何错误路径都要唤醒目标；否则 vCPU 永久阻塞。
- 从 VM0 发 probe 会 park Service VM（EL2 不转发 Service VM 的 fault）。
- 无超时/取消/多目标；DM 分发、completion_polling、kernel_handled 未做；
  H-148 保持 In Progress。
- UAPI 的 HC id/状态/偏移是复制常量，需与 hypervisor 同步。
