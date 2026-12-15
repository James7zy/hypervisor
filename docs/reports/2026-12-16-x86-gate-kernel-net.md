# x86 gate 内核带上网络（x86 virtio-net 的片 A）：切片报告

> 日期：2026-12-16。HV-69 的 x86 部分（AMD/Intel，QEMU）。设计见 [spec](../superpowers/specs/2026-12-16-x86-virtio-net.md)；本片是其中的片 A，片 B（DM 的 x86 `--vnet` 与门禁）仍未开始。

## 为什么要做

- RED 审计发现 x86 gate 内核根本没有网络栈：`tests/x86/linux/x86-linux.config` 设了 `CONFIG_NET=n`，pin 住的 bzImage `619cc90a` 里没有 INET、TUN、VIRTIO_NET。Service VM 和 VM2 用同一个内核，所以 DM 的 tap 后端和 VM2 的 virtio-net 驱动都无从谈起。DM 在 `main.c:218-221` 对 x86 拒绝 `--vnet`，那留给片 B。
- 先单独换内核、跑完现有门禁，这样回退就不会和 virtio-net 的问题混在一起。

## 改了什么

| commit | 内容 |
|---|---|
| `dc74e46f` | `x86-linux.config` 打开网络，关掉 NIC 驱动与 defconfig 随 NET 带出的其余选项；`tests/x86-linux-gate.sha256` 两行重新 pin。2 个文件，+50/-3。 |

- **打开**：`NET`、`INET`、`UNIX`、`NETDEVICES`、`NET_CORE`、`TUN`、`VIRTIO_NET`，够 Service VM 的 tap0 与 VM2 的 eth0 之间跑 ping 和 TCP。
- **关掉 `ETHERNET`**，并点名 `E1000`、`E1000E`、`R8169`：内建的 E1000E 会抢在门禁的 `e1000e_msix.ko` 之前绑定直通给 VM2 的 e1000e。
- **其余 `=n` 行**只是让 h292 里本来就关着的东西在 NET 打开后仍然关着（IPv6、netfilter、qdisc、无线、NFS、9p、audit、SELinux、packet socket……）。解析后的 `.config` 与 h292 相比没有去掉任何选项（除了编译器版本字符串）；新增的只有 NET 核心的默认项、`NET_FAILOVER` / `DIMLIB` 和 `SECCOMP_FILTER`。
- **没开 `VHOST` / `VHOST_NET`**：片 B 用 DM 的用户态 tap 后端；x86 的 vhost-net 还要再重建一次内核（审查提醒）。

### 构建

- 新树 `hv-artifacts/archive/x86net/x86-img`，与 h292 的树（`archive/h292/x86-img`）并排，源码相同，`build.sh` 用了 120 s。以后 x86 的树外模块都对着新树编。
- 编译器 gcc 13.3.0-6ubuntu2~24.04.2；h292 用的是 ~24.04.1（审查 minor 2）。内核不能逐字节复现旧版，这次本来也换了配置。

```mermaid
sequenceDiagram
    participant C as x86-linux.config
    participant B as build.sh（新树 archive/x86net/x86-img）
    participant P as cpio_multi.py
    participant G as 门禁（D）
    C->>B: NET/INET/UNIX/TUN/VIRTIO_NET 开，ETHERNET 关
    B->>B: bzImage 5418cbec，树外模块重编
    B->>P: 新 bzImage 与 6 个 .ko
    P->>P: 以 f9d6ac04 为底只换这些成员
    P-->>G: initramfs 0952fae6
    G->>G: 现有 x86 Linux / DM 门禁不改，svm 与 vmx 通过
```

### 设计模式

- 不新增结构：沿用已有的“改配置 → 新树重编 → 只换变化的成员 → 重新 pin”的镜像流程。

## gate 镜像

| 镜像 | 之前 | 之后 |
|---|---|---|
| x86 gate bzImage | `619cc90a…` | `5418cbec…` |
| x86 gate initramfs | `f9d6ac04…` | `0952fae6…` |

- initramfs 以 `f9d6ac04` 为底，用 `cpio_multi.py` 只换变化的成员；`build.sh` 自己打的包没有用，因为它会重新生成无关的用户态。
- **外层变化**：`guest/bzImage`，以及 `lib/` 下 5 个树外模块（`hcver`、`i2c_regchip`、`edu_dma`、`e1000e_msix`、`gpio-mockup`）。外层 `lib/hsm.ko`（`3c25beee`）逐字节不变，`bin/hyper-dm`（`59ebe0c9`）不变。
- **VM2 那层 `guest/initramfs.cpio.gz`**：同样 5 个模块，加 `hsm.ko`：原来是过时的 `1bb0b3d4`，现在是按当前源码编的 `3c25beee`，与外层相同。
    - **VM2 会加载这个 `hsm.ko`**（审查 minor 1）：`run_x86_dm_test.py:318` 在 VM2 里 `insmod /lib/hsm.ko` 后发 `dev assign`，期望被拒（`rc -1`），仍然通过。以后换 `hsm.ko` 两层都要换。
    - 那层的 `bin/hyper-dm` 仍是过时的 `cae61f99`，没有任何东西运行它。
- 备份 `*.pre-net`：本机 `hv-artifacts/archive/linux-gate-backup/x86-bzImage.pre-net`、`x86-initramfs.cpio.gz.pre-net`，D 上 `images/x86/bzImage.pre-net`、`initramfs.pre-net.cpio.gz`。arm64 镜像不变。

## 验证

- **验收**（D 的 QEMU，候选 `dc74e46f`，现有门禁一行不改）：

```
head dc74e46f make test-x86-linux (svm) rc=0 time=292s [D-ok on-D-s0]
head dc74e46f make X86=vmx test-x86-linux rc=0 time=121s [D-ok on-D-s0]
head dc74e46f make test-x86-dm (svm) rc=0 time=114s [D-ok on-D-s0]
head dc74e46f make X86=vmx test-x86-dm rc=0 time=68s [D-ok on-D-s0]
```

  - guest 启动时间不变：x86 Linux 门禁里 `/init at` svm 5.8 / 5.9 s（上一片 5.7 / 5.8 s），vmx 都是 3.3 s。
  - e1000e 直通照旧：`MSI-X: real-time VM2 --pt 0x38 (e1000e) … 5 MSI-X vectors each on its own`，svm 经 AMD-Vi 中断表、vmx 经 5 个 VT-d IRTE 重映射，屏蔽与解除屏蔽的投递结果与上一片相同。
  - VM2 的 io_req 与上一片（x86 vRTC）一致或只有抖动：x86 Linux 门禁 svm 2323 / 2323、vmx 2306 / 2307；关卡② 的 DM 门禁 svm 4792 / 4792、vmx 4742 / 4741。
  - 墙钟略增（x86 Linux svm 292 s 对 272 s，vmx 121 s 对 102 s），离超时都还远。
- **没有 host 测试**：只改内核配置与镜像。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/x86net-a/`（`sum`、各项 `*.log`；验收在 `xlin-*.log`、`adm-*.log`，镜像校验在 `pins.log`）。候选 `dc74e46f`，8 项全部 rc=0：

```
head dc74e46f make test-linux rc=0 time=350s [on-D-s0]
head dc74e46f make host-test rc=0 time=7s [NOT-ON-D]
head dc74e46f make test rc=0 time=803s [on-D-s0]
head dc74e46f make test-x86 (svm) rc=0 time=111s [on-D-s0]
head dc74e46f make X86=vmx test-x86 rc=0 time=113s [on-D-s0]
head dc74e46f rk3588 build rc=0 time=5s [NOT-ON-D]
head dc74e46f make test-x86-dm (svm) rc=0 time=113s [on-D-s0]
head dc74e46f make X86=vmx test-x86-dm rc=0 time=70s [on-D-s0]
```

## 独立审查

PASS，带 minor：

- **minor 1**：VM2 那层的 `hsm.ko` 也换了，而 VM2 确实加载它（见上）。本报告写明。
- **minor 2**：编译器小版本与 h292 不同（~24.04.2 对 ~24.04.1）。接受。
- **提醒**：内核没有 `VHOST` / `VHOST_NET`，x86 vhost-net 需要再重建内核。已写进 spec 的“片 A 结果”。

## 墙钟

- 11:32 上一片文档提交 `2d2bb1dc` 之后开始：11:39–11:41 `build.sh`（120 s）；11:43 提交 `dc74e46f`；验收约 11:45 到 11:56，关卡② 到约 12:22；本文档约 12:30。总共约 1 小时。

## 已知缺口

- ~~**片 B 未做**：DM 仍拒绝 x86 的 `--vnet`，门禁还没有 net 检查。~~ 已解决，见 [x86 virtio-net 报告](2026-12-16-x86-virtio-net.md)。
- ~~**x86 vhost-net 要再换一次内核**（没有 `VHOST` / `VHOST_NET`），还要给 virtio-pci 传输补 `kick_fd`（见 [x86 virtio-net 报告](2026-12-16-x86-virtio-net.md)）。~~ 已解决，见 [x86 vhost-net 报告](2026-12-16-x86-vhost-net.md)。
- **VM2 那层的 `bin/hyper-dm` 过时**（`cae61f99`），没有东西运行它。
- **内核不能逐字节复现 h292**（编译器小版本不同）。
