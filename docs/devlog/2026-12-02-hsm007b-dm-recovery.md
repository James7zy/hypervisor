# HSM-007/通用-b：DM 崩溃恢复

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-hsm007b-dm-recovery.md)，设计见
> [spec](../superpowers/specs/2026-12-02-hsm007b-dm-recovery-design.md)。

## 做了什么

- HSM 记录附着 DM 的 fd（`dm_file`）与每个交出的槽的属主 fd（`owner[]`）。
- WAIT 只给附着的 DM，COMPLETE 只收拿走该槽的 fd，否则 EPERM。
- `release()`：fd 关闭（含崩溃）时把它持有的槽放回队列；附着的 DM 关闭后消费者保持运行、等新 DM 接管。
- 测试钩子：`hyper-dm --hold`（拿一个请求后不应答）、`hsm_test <vm> steal <slot>`（用别的 fd 完成）。

## 怎么用

```sh
# DM 挂了，VM1 卡在一次转发的 MMIO 上：直接再起一个同一 VM 的 DM
/hyper-dm --vmid 1 --vcon &      # ATTACH 接管，先把欠着的请求服务完
```

## 怎么排查

- 新 DM 的 ATTACH 返回 EBUSY：消费者在服务别的 VM，或旧 DM 的 fd 还活着（例如被 fork 出去的子进程持有）。
- WAIT / COMPLETE 返回 EPERM：不是附着 DM 的 fd，或槽不是这个 fd 拿走的。
- STOP 返回 EBUSY 而 DM 已经不在：还有请求欠着，起一个新 DM 把它们服务完再 STOP。

## 为什么这样做

- 原来任何打开 `/dev/acrn_hsm` 的 fd 都能完成别人的请求，DM 一死对应 vCPU 就永远阻塞、STOP 永远 EBUSY、新
  ATTACH 也 EBUSY——只能重启 Service VM。DM-Core 动态部分要反复起停 DM，这个缺口必须先补。
