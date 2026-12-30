# DM-019：virtio-rnd 后端

**状态**：实现完成、自测通过，待关卡②（架构师）。
**Linear**：H-193（DM-019）。
**架构覆盖**：通用。后端经 `virtio_attach` 挂在各 arch 自己链接的传输上：arm64 是 virtio-mmio（gate 在这里），x86 是
virtio-pci（`make dm-x86` 编过；x86 的 Linux gate 没接，见"不做"）。
**时间盒**：半天（12-03）。到期没做完的记成已知缺口。
**风险**：R1（DM 用户态的虚拟设备；guest 内核配置只加模块）。不改 hypervisor 代码。

## 现状（`git grep -n "virtio_console\|virtio_net\|virtio_rnd" devicemodel Makefile tests`、`grep HW_RANDOM guest/linux-6.12-qemu_virt.config` 核实）

- **后端怎么挂**：后端填 `struct virtio_ops`、把 `struct virtio_base` 放在自己结构体第一个成员，`virtio_attach(base, device_id, where)`
  注册到本 arch 唯一链接的传输（arm64 `hw/virtio_mmio.c`，x86 `hw/virtio_pci.c`）。`main.c` 的 `next_where` 按顺序发位置：arm64 是
  线表里最低的空线（97 起，一线一个 virtio-mmio 槽，设备树按已用槽位自动写 `virtio_mmio@…` 节点，`fdt.c`），x86 是 PCI slot 1 起。
- **已有后端**：`hw/virtio_console.c`、`hw/virtio_block.c`、`hw/virtio_net.c` 都是本工程自写（ACRN 的版本依赖 mevent、多线程、
  VBS-K）；只有 split ring 的几个函数是 vendor 的（`third_party/acrn/devicemodel/virtio_vq.c`，`NOTICE` 登记 14d244b99）。
  `qnotify` 在 DM 的单线程 io_req 循环里同步执行。
- **ACRN 的 `virtio_rnd.c`**（`../acrn-hypervisor/devicemodel/hw/pci/virtio/virtio_rnd.c`，14d244b99 与当前 HEAD 相同）：一个队列、
  64 项；`notify` 唤醒一个 rx 线程，线程对每条链 `vq_getchain(…, &iov, 1, NULL)`（只取一段、不取 flags）后 `read(/dev/random)`，
  读不到就 `vq_retchain` 等下一次 notify；外加 VBS-K（内核后端）与 PCI vdev 注册。版权头是 Nahanni Systems 的 BSD-2-Clause。
- **gate 内核**：`guest/linux-6.12-qemu_virt.config` 第 1290 行 `# CONFIG_HW_RANDOM is not set`；没有 `CONFIG_MODVERSIONS`，
  模块只看 vermagic（`6.12.103-hv+ SMP mod_unload aarch64`）。树里没有任何内建代码引用 `CONFIG_HW_RANDOM*`
  （`grep -rn CONFIG_HW_RANDOM` 只命中 `drivers/char/hw_random/`）。
- **x86**：`virtio_pci.c` 的 `class_of` 对不认识的设备号给 `0xFF0000`，这正是 QEMU virtio-rng-pci 用的类码，x86 侧不用改代码。
  x86 的 DM gate（`run_x86_dm_test.py`）只挂 console 与 disk，x86 guest 配置没有 `HW_RANDOM`。

## 决定

### D1 vendor ACRN 的 VBS-U 路径，按本 DM 的 virtio 核心改

文件放 `third_party/acrn/devicemodel/virtio_rnd.c`，保留原版权头（SPDX `BSD-2-Clause`），文件头列出改动，`NOTICE` 登记来源
14d244b99（ADR-0024 的 vendor 清单、ADR-0031 的规则）。改动：

| ACRN | 本工程 | 原因 |
|---|---|---|
| PCI vdev 类型（`DEFINE_PCI_DEVTYPE`） | `virtio_rnd_init(ctx, where, fd)` → `virtio_attach(VIRTIO_ID_RNG)` | 传输由 arch 决定，后端不认 PCI |
| 自己打开 `/dev/random` | 调用方传 fd，DM 打开 `/dev/urandom` | 票面要求 urandom；host 测试能换成管道注入短读 |
| rx 线程 + 互斥锁 + VBS-K | 在 `qnotify` 里同步处理 | DM 是单线程循环；urandom 不阻塞（2026-12-30 更正：内核随机数有种子之后才不阻塞，DM 在创建 VM 之前先等，见 [spec](2026-12-30-dm-rng-seed-wait.md)） |
| 每条链只取 1 段、不看 flags | 至多 16 段，一次 `readv` 填满；链里有设备只读段就整条拒绝（used 长度 0，不读熵源，计 `refused`） | guest 不可信：不能往驱动标成只读的缓冲写 |
| 读失败 / 读到 0：`vq_retchain` 等下次 notify | 按实际读到的长度（可能是 0）交还 | 驱动在等这块缓冲，不会再 notify；交还 0 字节它会重发 |
| `virtio_rnd_reset` = `virtio_reset_dev` + VBS-K | 不设 `reset`，核心自己复位 base | 去掉 VBS-K 后两者等价 |

短读：`readv` 返回多少，used 长度就是多少，后面的缓冲不碰。单个请求的上限是 16 段 × 段长，段必须落在 guest RAM 内
（`paddr_guest2host` 校验），所以一次最多读约 16 × 128 MB；guest 自己拖慢的是自己的 DM。

### D2 DM 命令行与 gate

`--vrnd`（与 `--kernel` 一起）。设备顺序 console、disk、NIC、熵源；gate 四个都给，arm64 上熵源是线 100、`virtio_mmio@b000600`、
`virtio3`。退出时多打一行 `dm: vmN rng bytes B refused R`。

### D3 guest 内核：只加模块，Image 不变（架构师决定）

`guest/linux-6.12-qemu_virt.config` 加 `CONFIG_HW_RANDOM=m`、`CONFIG_HW_RANDOM_VIRTIO=m`；`olddefconfig` 默认还会把
`HW_RANDOM_ARM_SMCCC_TRNG` 设成 `m`，显式关掉：hypervisor 不实现 SMCCC TRNG，这个模块被谁加载都会打到 unknown 路径。其余带出的
`HW_RANDOM_*` 都是 `is not set`。在私有副本 `../linux-6.12.103-rng` 里 `make modules`：vmlinux 与 Image 没有重链（时间戳与 sha256
都不变，`bd67015b…`），树里没有一个 `.cmd` 依赖 `include/config/HW_RANDOM*`。`rng-core.ko`、`virtio-rng.ko` 的 vermagic 与钉住的
Image 一致；gate 里两个模块在钉住的 Image 上 `insmod` 成功（`rng_current` 是 `virtio_rng.0`）——这是最终证据。

### D4 GoF 对照

- **复用**：`struct virtio_ops`（ACRN 的设备操作表，Strategy 的函数指针表形态）与传输接缝 `virtio_attach`（Bridge：后端与传输
  各自变化）原样用，和 console / blk / net 同一种接法；熵源是一个 fd，和 net 的 tap fd 一样由调用方注入。
- **放弃**：给熵源抽一个"source"接口或函数指针（只有 urandom 一种，fd 已经能在测试里换成管道）；保留 ACRN 的线程模型或
  `dm_add_fd` 事件源（urandom 不阻塞，同步处理就够；2026-12-30 更正同上表）。

## 时序

```mermaid
sequenceDiagram
    participant G as VM2 virtio-rng 驱动
    participant HV as hypervisor（EL2）
    participant DM as hyper-dm（VM0）
    participant U as /dev/urandom
    G->>G: 把一块可写缓冲放进 requestq
    G->>HV: 写 QUEUE_NOTIFY（Stage-2 未映射）
    HV->>DM: io_req（经 HSM）
    DM->>DM: virtio_mmio → virtio_rnd_notify：vq_getchain 取链与 flags
    alt 链里全是设备可写段
        DM->>U: readv(iov, n)
        U-->>DM: k 字节（k ≤ 缓冲总长）
        DM->>DM: vq_relchain(idx, k)
    else 有设备只读段
        DM->>DM: vq_relchain(idx, 0)，refused++
    end
    DM->>HV: vq_endchains → 线 100 脉冲；IO_REQ_COMPLETE
    HV-->>G: 中断，驱动取 used 长度
```

## 改动

| 位置 | 内容 |
|---|---|
| `third_party/acrn/devicemodel/virtio_rnd.c`（新，vendor） | D1 |
| `devicemodel/include/virtio_rnd.h`（新） | `virtio_rnd_init`、`virtio_rnd_counts` |
| `devicemodel/core/main.c` | `--vrnd`：打开 `/dev/urandom`、取位置、注册；退出时打印计数 |
| `Makefile` | `hyper-dm` / `hyper-dm-x86` 链接它；`virtio_rnd_test` 进 `host-test` |
| `NOTICE` | 登记 vendor 文件 |
| `guest/linux-6.12-qemu_virt.config` | D3 |
| `tests/host/virtio_rnd_test.c`（新） | 见"验证" |
| `tests/run_linux_xvm_test.py` | DM 加 `--vrnd`；VM2 节点表、virtio 设备表多一项；hwrng 检查；DM 退出行多一行 |
| `tests/linux-gate.sha256` | 只换第 2 行 |

## 不做

- 硬件 RNG 直通（票面明确不做）。
- x86 的 Linux gate 接 virtio-rng：要改 x86 guest 配置（`HW_RANDOM`、`HW_RANDOM_VIRTIO`）、重建钉住的 bzImage
  （`tests/x86-linux-gate.sha256`）、改 `run_x86_dm_test.py` 的 lspci / iomem 期望。不便宜，记成 AMD 后续。**触发**：下一次因别的原因
  重建 x86 gate 的 bzImage，或开 AMD 侧的 virtio 设备收尾票。
- 速率限制、多个熵设备、`/dev/random` 可选。

## 验证

- **host**（`make host-test`）：`virtio_rnd_test` 经 virtio-mmio 寄存器驱动后端，熵源是测试控制的非阻塞管道：设备号 4、只提供
  `VERSION_1`、没有配置空间、第二次 init `-EBUSY`；两段可写链按顺序填满、used 长度 48、缓冲之后不碰、发了中断；短读（剩 16 字节给
  64 字节缓冲）used 16；熵源空（`EAGAIN`）仍交还、used 0；链里有只读段（第二段或唯一一段）整条拒绝：不写、不从熵源取、used 0；
  计数；最后换成真的 `/dev/urandom` 填 128 字节。
- **Linux gate**（`make test-linux`，钉住的 Image + 本票 initramfs）：VM2 的设备树多 `virtio_mmio@b000600`；`virtio_mmio` 加载后
  第 4 个设备是 `0x0004`；`insmod rng-core.ko virtio-rng.ko` 后 `rng_current` 为 `virtio_rng.N`；从 `/dev/hwrng` 读两次 4 KiB：
  都是 4096 字节、两次不同、第一次至少有 200 种字节值（全零或常数只有 1 种）；`/proc/interrupts` 里 `GICv3 100 Edge virtio3` 计数
  大于 0；DM 退出行 `rng bytes ≥ 8192 refused 0`。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`virtio_rnd PASS (61 assertions)` |
| `make dm` / `make dm-x86` | 退出码 0 / 0（x86 的 `virtio_pci.c` 未改） |
| `make test`（4 项静态检查 + QEMU 场景） | 退出码 0（43 个 `ALL PASS`）；唯一的 `FAIL:` 行是 pause-fault 故意的负面预言 |
| `make test-linux LINUX_INITRD=…/build/gate/initramfs.cpio.gz`（Image 用钉住的 `bd67015b…`） | 第 1 轮退出码 0（`Linux XVM PASS`） |
| `test-x86-dm` | 未跑：x86 gate 没有挂熵设备（见"不做"） |

本票的 gate 输出：

```
DM-014/ARM: VM2's device tree from the Service VM's: … virtio_mmio@b000000 virtio_mmio@b000200 virtio_mmio@b000400 virtio_mmio@b000600; hsm only in VM0
DM-019: VM2 hwrng virtio_rng.0 (line 100), two 4 KiB reads differ, 256 distinct byte values, virtio3 interrupts 130; vm2 rng bytes 8320 refused 0
```

VM0 / VM1 与 VM2 的其余既有检查同一轮照常通过。

**镜像**：Image 不变（`bd67015b…`，第 1 行未动）。initramfs 是 worktree 的 `build/gate/initramfs.cpio.gz`（7085844 字节），sha256
`285aa53c733bd2e60c5ddd7021696f7aa4c563f449d0317c6c7b441fb7f49053`，以 `/tmp/initramfs.cpio.gz`（`48c6b1e6…`）为底：VM2 的 initrd 加
`rng-core.ko`、`virtio-rng.ko`，根目录的 `/hyper-dm` 换成本票的。合入后换装：先确认 `/tmp/initramfs.cpio.gz` 仍是 `48c6b1e6…`（否则以新的
为底按 linux-gate devlog 的 H-193 修订重做），再拷过去并 `sha256sum -c tests/linux-gate.sha256`。

**变异**（副本上做，源文件不动；gate 那一项临时换第 2 行 sha，跑完恢复）：

| 变异 | 结果 |
|---|---|
| 不查 WRITE 位 | 被抓（只读段的两条断言） |
| 只查链的第一段 | 被抓（`W, R` 链） |
| used 长度写缓冲总长 | 被抓（短读、空熵源） |
| 读失败时 `vq_retchain` 不交还（上游行为） | 被抓（used idx 不前进） |
| `readv` 只填第一段 | 被抓（两段链） |
| 设备号写成 console | 被抓 |
| 不调 `vq_endchains` | 被抓（中断计数） |
| 拒绝时仍从熵源读 | 被抓（缓冲被写、管道余量） |
| 第二次 init 不回 `-EBUSY` | 被抓 |
| gate：DM 打开 `/dev/zero` 而不是 `/dev/urandom` | 被抓：`make test-linux` 退出码 2，`['virtio_rng.0', '4096', 'same', '1']` |

**已知缺口**：
- x86 的 Linux gate 没有挂熵设备（"不做"里的触发条件）。
- 没有在真板上跑过。
