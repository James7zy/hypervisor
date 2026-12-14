# vhost 启动失败时置 DEVICE_NEEDS_RESET：切片报告

> 日期：2026-12-14。DM-023 vhost 后端接入（Jira HV-69）的已知缺口，来自 [virtio-net vhost 报告](2026-12-14-virtio-net-vhost.md)。设计见 [spec](../superpowers/specs/2026-12-14-vhost-needs-reset.md)。

## 改了什么

| commit | 内容 |
|---|---|
| `e1723ad4` | 新增 `virtio_needs_reset()`，仿 ACRN 的 `virtio_config_changed`；改 `virtio_set_status`；vhost-net 和 vhost-vsock 的失败分支调用新函数。 |
| `7f17dee9` | host 测试：virtio_vhost 418 条断言，virtio_mmio 192 条，virtio_pci 211 条；两个 gate 的 initramfs 重新 pin（arm64 ed58fb25，x86 025e1bca），里面只换了 DM。 |

### `e1723ad4` 的行为

- **`virtio_needs_reset()`**：
    - 置 status 的 0x40 和 isr 的 config 位（0x2）；
    - 只在 DRIVER_OK 已置时，经 `transport->notify(base, NULL)` 发中断。`NULL` 表示配置变更，已在 `virtio.h` 注明。
- **`virtio_set_status`**：
    - 驱动写进来的 0x40 一律丢弃；
    - 设备自己置的 0x40 保留；
    - 置了 0x40 之后，非 0 的 status 不再交给后端的 status 钩子，所以 vhost 不会重试；
    - 写 0 照旧复位，status 和 isr 一起清零。
- **调用点**：vhost-net 和 vhost-vsock 启动失败时，先停掉 vhost，再调用 `virtio_needs_reset()`。
- **transport 不用改**：virtio-mmio 和 virtio-pci 的 notify 本来就不看 vq。
    - virtio-mmio：有 irqfd 走 irqfd，没有就发 pulse。
    - virtio-pci：拉高 INTx，读 ISR 清零。

## 验证

- **门禁**：
    - 测试专家 subagent 独立跑，@`7f17dee9` 全部 rc=0：host-test、test-linux、test-x86（svm）、test、vmx、rk3588 build，以及 svm 和 vmx 下各一次 `test-x86-dm`。
    - 两份镜像里的 DM 与本提交编出来的逐字节一致。
- **正常路径不会误触发**：
    - test-linux 里 vhost-net 和 vhost-vsock 场景照常通过：ping 3/3，vsock 双向各传 64 KiB；
    - 日志里搜不到 `needs reset` 或 vhost 错误行。
- **RED**：改动前，新增断言在三个测试里都在运行时失败。
    - 第 5 条规则（DRIVER_OK 没置时不发中断）另做了一个“总是发中断”的反例实现，确认测试能抓住它。

## 独立审查：PASS with minors，均接受不改

1. **`apply_features` 的门控**：设备如果在 FEATURES_OK 之前就进入 NEEDS_RESET，之后驱动写 FEATURES_OK 仍会调用 `apply_features`。今天走不到：只有 FEATURES_OK 和 DRIVER_OK 都置上之后，vhost 才会启动。
2. **测试里的残留**：RED 阶段为了编译通过而写的弱符号声明还留在测试里。不影响结果。
3. **irqfd 断言偏宽**：用例接受 irqfd 或 pulse 任意一种，spec 第 3 条本来就允许两种。
4. **DRIVER_OK 没置时 isr 仍带 config 位**：下一次中断会顺带报出去，Linux 只会多读一次 config，无害。今天也走不到。

如果现在改这几处，候选提交会变，全量门禁就要重跑，不值得。

## 已接受的差异

- **gate 里没有真正触发过 vhost 启动失败**：要触发就得往 DM 加一个只为测试服务的开关。spec 第 3 条已经说了这种情况不做，所以这条路径只在 host 测试里覆盖。
- **guest 侧不恢复**：Linux 6.12 的 virtio 核心不处理 NEEDS_RESET，只调用驱动的 `config_changed`。设备停着，但 guest 能从 `/sys/bus/virtio/devices/*/status` 看到 0x40。
- **x86 的 vhost 仍不支持**：virtio-pci 还没有 `kick_fd`。HV-69 因此保持打开。

## 墙钟

约 1 小时 40 分钟（10:58 到 11:42 是关卡②，其中门禁约 35 分钟，`test-x86-dm` 两次）。
