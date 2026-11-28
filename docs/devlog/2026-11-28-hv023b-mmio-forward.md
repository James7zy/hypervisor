# HV-023b：MMIO 未命中转发与 IO 等待/唤醒

> 2026-11-28。实现 commit `7118c90`，测试 `4739e3f`。报告见
> [切片报告](../reports/2026-11-28-hv023b-mmio-forward.md)，设计见
> [spec](../superpowers/specs/2026-11-28-hv023b-mmio-forward-design.md)。

## 它做什么

HV-023a 本地模拟已注册设备；HV-025b 给了共享页和 GPA。HV-023b 把两者接起来：
**用户 VM 访问一个没有注册 handler 的 IPA** 时，不再直接 park，而是发布 io_req、
阻塞该 vCPU，等 Service VM 完成后回填寄存器并唤醒。

## 谁处理什么

| 角色 | 动作 |
|---|---|
| 用户 VM vCPU | 访问未注册 IPA → Stage-2 fault → EL2 发布请求并阻塞 |
| hypervisor | `io_req_publish`、`BLOCK_IO`、put 式保存、`hv_restore`；完成后回填/唤醒 |
| Service VM | 读共享页、写结果、`COMPLETE`、`HC_IO_REQ_DONE` |
| 已注册设备 | 仍走本地 `mmio_bus_dispatch`，不转发 |

转发只覆盖 **ISV=1 单寄存器**。ISV=0/LDP/STP 的远端回填更复杂，仍 fail-closed。

## 等待状态

新增 `VCPU_BLOCKED_IO`（与 SUSPEND 的 `VCPU_BLOCKED` 分开）：

- 普通中断的 `sched_wake()` 不碰它；只有 `sched_wake_io()`（来自
  `HC_IO_REQ_DONE`）能释放。
- `sched_vm_resume()` 不伪造完成；`PSCI_AFFINITY_INFO` 把它计为 ON。
- 阻塞用 **put 式保存**：vGIC 影子 + vtimer 以 IMASK 保存，过期 deadline 在 resume
  时重新拉起。`vcpu_arch_block` 是 SUSPEND 的“定时器保持 live 作为唤醒源”语义，
  不适用于 IO 等待。

## Hypercall

| 字段 | 值 |
|---|---|
| id | `HC_IO_REQ_DONE = 0x87000201` |
| 角色 | Service VM |
| `a1` | 目标 vmid |
| `a2` | 目标 VM-local vCPU 索引 |
| 成功 | 回填读结果、`ELR += 4`、slot 释放、vCPU 唤醒 |
| 失败 | 非法/自身/未知 vmid `HC_ENODEV`；a2 越界 `HC_EINVAL`；未 COMPLETE 或未在等待 `HC_EBUSY`（可重试） |

`HC_EBUSY` 是正常瞬态：请求在 `BLOCK_IO` CAS 之前发布，Service VM 可能先看到
COMPLETE；有界重试即可。

## 验证

- host：`data_abort_test` 覆盖转发成功、Service VM 不转发、槽忙、CAS 失败释放；
  `hypercall PASS (85)`；`sched`/`vcpu_state` 覆盖新状态与唤醒隔离。
- QEMU dual SVM `mmio_fwd`：VM1 读 `0x09010000` 得到 `0xCAFEF00D`，VM1 写
  `0xA5A5C3C3` 由 VM0 校验；`handled 2` 与两条 done。
- `make test` 27 组 ALL PASS；`make test-linux` `Linux XVM PASS`。

## 已知限制

- 无超时；Service VM 不完成时目标永远阻塞。
- SYSTEM_OFF 不清理 PENDING slot（DONE 返回 EBUSY）。
- ISV=0/pair 不转发。
- QEMU 只证明往返；阻塞本身由 host 状态机/调度测试与代码证明。
