# DM-016：VM 间共享内存（ivshmem-plain，BAR2 陷入由 DM 服务）

**状态**：实现完成、自测通过，待关卡②（架构师）。分支已 rebase 到 develop `aa5d094`。
**Linear**：H-171（DM-016）。直接映射 BAR2 拆到 H-284（R3）。
**架构覆盖**：通用。设备与 PCI 核心的钩子是 arch 无关代码；ARM 在 DM-012/ARM 的 ECAM 总线上过 Linux gate；x86 走 CF8/CFC 总线，
`make dm-x86` 编过，x86 的 Linux gate 不接（AMD 跟进票）。
**时间盒**：1 天（12-03，架构师选定方案 B 起算）。
**风险**：R1（DM 用户态的虚拟设备与 PCI 核心的一个可选回调）。不改 hypervisor、HSM 与 Stage-2。

## 现状（`grep` 核实）

- **PCI 核心**（`devicemodel/core/pci_core.c`）：`bar_decode` 把内存 BAR 登记进 DM-010 的 MMIO 范围表；guest 改 BAR 地址（`bar_write`）
  或切换命令寄存器的 MEMEN（`cfg_write`）时先注销旧范围再登记新的。设备收到的只有 `vdev_barread/vdev_barwrite`；**没有**“BAR 换了位置”
  的回调。ACRN 的 `pci_vdev_ops` 也没有（它的 `ivshmem.c` 留着 TODO：guest 重编程 BAR2 后共享内存失效）。bhyve 有 `pe_baraddr`。
- **ARM 总线**（DM-012/ARM）：BAR 窗口 `0x1000_0000`–`0x3F00_0000`（`guest_layout.h`），只有 00:00.0 主桥，没有带 BAR 的设备。
- **把 Service VM 的内存给 VM2 的唯一路径**是 `HV_HSM_IOCTL_SET_MEMSEG`（ADR-0038 规则 5）：每个 VM 一段（第二次 EBUSY，`hsm.c:808`），
  没有解除映射的 ioctl，页一直钉到 VM_DESTROY。`MEM_REGION` ioctl 只映射 HSM 自己的一页。
- **hypervisor 的 `HC_VM_MEM_REGION`**：对 post-launched VM，MAP 的目标 IPA 必须落在 `[mem_base, mem_base + mem_size)`
  （ADR-0038 规则 4，`hypercall.c:374-378`；`hypercall_test.c` 断言 `0x3FFF_F000` 与设备区都回 EINVAL）。VM2 的窗口是
  `0x4000_0000` + 128 MB，DM 把它整个给了 RAM（`main.c` 的 `ram_size = GUEST_RAM_MAX`）。BAR 窗口全在它下面。来源页的归属检查（HV-039：
  来源必须在调用者已配置的 RAM 里）对 `/dev/shm` 的页是通过的，被拒的是目标地址。已启动的 VM 还要先暂停并静默才能 MAP/UNMAP。
- **VM2 的 MMIO 转发**（`hypervisor/arch/arm64/vmexit/data_abort_mmio.c`）：只有 ISV=1 的访问会转给 DM（`mmio_forward`，宽度来自 SAS：
  1/2/4/8 字节）。ISV=0 走取指解码（ADR-0029），但解码出的访问只派发给 EL2 本地的总线（`mmio_dispatch_one`），转发范围里没有本地设备，
  于是 vCPU 被停住。所以 guest 访问 DM 的 BAR 只能用不带写回的单寄存器 LDR/STR（含 LDRB/LDRH，8 字节 `ldr x`）；LDP/STP、
  前/后变址、SIMD 都会停住 vCPU。独占与原子指令（LDXR/STXR、LSE）对陷入的内存没有意义。
- **gate 内核**：`PCI=y`、`SYSFS=y`；arm64 用 `asm-generic/pci.h` 的 `ARCH_GENERIC_PCI_MMAP_RESOURCE`，sysfs 的 `resourceN` 可以 mmap
  （非 WC 用 `pgprot_device`）；没有 `DEVMEM`。Service VM 有 `TMPFS`、`SHMEM`。

## 决定

### D1 方案：B，BAR2 陷入由 DM 服务（架构师 12-03 裁定）

| 方案 | 内容 | 结论 |
|---|---|---|
| A 直接映射 | guest 写 BAR2 时 DM 经 HSM 把 `/dev/shm` 的页映射到 BAR2 的 IPA，换位置时解除再映射 | **本票不做**，拆为 H-284（R3）。要改三层：hypervisor 给 post-launched VM 第二个 MAP 窗口（ADR-0038 规则 4 的修订）；HSM 允许每个 VM 多段并提供 `UNSET_MEMSEG`（先解除映射再解除固定）；DM 在 BAR 换位置时暂停、静默 VM 再映射。还要先证明 vCPU 阻塞在 io_req 上时 VM 能静默。超出 1 天的时间盒 |
| **B 陷入** | BAR2 和 BAR0 一样不映射，guest 每次访问经 io_req 到 DM，DM 用自己对 `/dev/shm/<name>` 的 mmap 读写 | **选中**。只动 DM；BAR 换位置由核心原有的范围重登记处理 |
| C 塞进 RAM 窗口 | 缩小 VM2 的 RAM，把共享内存拼进 RAM 窗口的尾部，一次 SET_MEMSEG；设备树里给一个固定的预取窗口 | 否决：BAR 换位置无法跟随，依赖 Linux 恰好把 BAR2 放进那个窗口，还挪用了 RAM 窗口的语义 |

B 的代价写成 `ivshmem.c` 头部的 `ponytail:` 注释：每次访问一次 io_req 往返；8 字节访问在核心里拆成两个 4 字节（不是单次原子）；
guest 的原子指令在 BAR2 上不可用。**触发**：出现吞吐或原子操作的需求 → H-284，映射/解除映射放进 `ivshmem_baraddr`。

### D2 设备：ivshmem-plain，自写，不 vendor

身份照 QEMU 的 ivshmem 规范与 ACRN：`1af4:1110`，class `0x05`（subclass 0，RAM），revision 1，header type 0，无中断 pin，无 capability。
BAR0：32 位、256 字节寄存器块；IntrMask（0x0）、IntrStatus（0x4）、IVPosition（0x8）读 0（ACRN 的值，plain 没有 peer ID），
门铃（0xC）与其余读全 1，写全部丢弃。没有 BAR1（MSI-X）：ARM 总线没有 MSI，plain 也不需要中断。BAR2：64 位、不可预取、大小等于共享内存。

没有 vendor ACRN 的 `ivshmem.c`：它的 409 行里 hv-land 一半（`vm_add_hv_vdev`）、`vm_map_memseg_vma`、MB 单位的 [2 MB, 512 MB] 尺寸、
BAR1、`DEFINE_PCI_DEVTYPE`/`pr_*`/`dm_strtoui`/`vdev_deinit` 都要删或换，剩下的只是 ID、寄存器偏移和 shm 的“打开或创建”规则。
这些作为“接口照抄”登记进 `NOTICE`（ACRN 14d244b99），实现是自己的（约 200 行）。

### D3 后备与选项

`--ivshmem NAME[,SIZE]`（只与 `--kernel` 一起）。ACRN 写法是 `-s N,ivshmem,dm:/name,size_MB`；我们没有 `-s` 槽位语法和 hv-land，
所以去掉前缀和槽位，大小改按字节（`strtoull` base 0），因为下限是 4 KiB，不能用 MB。

- 名字：非空、不含 `/`，对应 `shm_open("/NAME")`，即 Service VM 的 `/dev/shm/NAME`。
- 大小：2 的幂，4 KiB ≤ SIZE ≤ 512 MiB（ACRN 的上限），默认 1 MiB；超出、不是 2 的幂、带符号或有尾巴的都是 `-EINVAL`。
  合法但放不进 arch 的 BAR 窗口时 `pci_emul_alloc_bar` 回 `-ENOSPC`（ARM 窗口里放不下按 512 MiB 对齐的 512 MiB）。
- 打开规则照 ACRN：`O_CREAT | O_EXCL` 成功就是创建者，`ftruncate` 到 SIZE；已存在就打开，大小必须相等（否则 `-EINVAL`）。
  先分配 BAR 再碰 shm，BAR 放不下时不会留下对象；创建后失败则 `shm_unlink`。DM 退出不删对象（ACRN 同理：对端或重启的 DM 还能连上）。
- 槽位：bus 0 上第一个空槽（ARM 是 1；x86 排在 virtio-pci 之后）。

### D4 BAR2 的数据通路与边界

`vdev_barread/vdev_barwrite` 对 BAR2 用 `volatile` 的 1/2/4/8 字节读写 DM 的 mmap。guest 不可信：每次访问先检查宽度为 1/2/4/8、按宽度对齐、
`off < size` 且 `width <= size - off`（相减，不会回绕）——核心已经把访问限制在 BAR 之内，这里再按映射的大小查一次。不合格的读回全 1、
写丢弃，第一次记一行日志，全部计入 `refused`。DM 退出时打印 `dm: vmN ivshmem reads R writes W refused K`。

### D5 PCI 核心：可选回调 `vdev_baraddr`

架构师要求加上（H-284 复用）。签名照 bhyve 的 `pe_baraddr`：`(ctx, pi, baridx, enabled, address)`。`bar_decode` 在范围表变化**之后**调用：
关掉解码或搬走时 `enabled = 0` 带旧地址，登记成功时 `enabled = 1` 带新地址；范围表拒绝的搬动（盖住别的范围）不报 `enabled = 1`。
分配（`pci_emul_alloc_bar`）、命令寄存器的 MEMEN 切换、BAR 写、`init_pci` 拆总线、`vdev_init` 失败的回滚都经过 `bar_decode`，所以都会回调。

方案 B 里核心已经会在搬动时重登记 BAR0、BAR2 的范围，ivshmem 不必再登记；它的 `ivshmem_baraddr` 只在 BAR2 开始解码时打印
`dm: ivshmem-pci-1 BAR2 at 0x…`，gate 用这一行核对 DM 看到的位置与 guest sysfs 的一致。H-284 在这里做映射与解除映射。

### D6 PCI 核心：重叠的 BAR 在对方离开后重试登记

第一次 gate 暴露了 DM-012 的核心里的一个缺口（那时总线上没有带 BAR 的设备）。VM2 的 Linux 在启动时重新分配 BAR：它把 1 MiB 的 BAR2 放到
`0x1000_0000`（BAR0 原来的位置），把 BAR0 放到 `0x1010_0000`，一次写一个寄存器（64 位 BAR 前后会关掉解码）。BAR2 先写，和还在原处的 BAR0
重叠，`register_mem` 回 `-EEXIST`，BAR2 不登记；随后 BAR0 搬走，但没有任何东西再去登记 BAR2，于是 `resource2` 读出全 1。真实硬件上
BAR 各自独立译码，短暂重叠没有后果。

修法放在核心的共同实现里：新函数 `bars_retry` 对所有开着解码的设备再走一遍 `bars_decode(d, 1)`（已登记的 BAR 直接跳过）。只在有范围
**离开**范围表之后调用：一个已登记的 BAR 搬动之后，以及某个设备关掉 MEMEN 之后。仍然重叠的 BAR 会再打印一次 “not decoded”。

### D7 GoF 对照

- **复用**：`pci_vdev_ops` 本身就是 Strategy 的函数指针表；新回调是其中一个可选的 hook（Template Method 的钩子形态：核心定流程，
  设备填一步），落在核心已有的唯一状态变化点 `bar_decode`。设备经 DM-010 范围表被回调，沿用 Command/回调表。
- **放弃**：Observer（多个订阅者的 BAR 变更通知）——每个 BAR 只属于一个设备，一个回调就够；为 BAR2 引入单独的“内存后备”抽象
  （Bridge：陷入后备 / 映射后备）——现在只有一种后备，H-284 再决定是否需要。

## 时序

```mermaid
sequenceDiagram
    participant S as Service VM 进程（gate 的 dd / od）
    participant M as /dev/shm/hyper-shm
    participant DM as hyper-dm（VM0）
    participant HV as hypervisor（EL2）
    participant G as VM2 用户态（resource_peek）
    S->>M: 写 "HYPERSHM"（DM 启动前）
    DM->>M: shm_open（已存在，大小相符）+ mmap
    G->>HV: ldr w, [resource2 映射 + off]（Stage-2 未映射，ISV=1）
    HV->>DM: io_req（mmio_forward）
    DM->>DM: emulate_mem → bar_access → ivshmem_barread：查宽度/对齐/范围
    DM->>M: volatile 读
    DM-->>HV: IO_REQ_COMPLETE（值）
    HV-->>G: x0 = "HYPE"
    S->>M: 写 "LIVE"（VM2 运行中）
    G->>HV: str w, [... + 0xffffc]
    HV->>DM: io_req（写）
    DM->>M: volatile 写
    S->>M: od 读回应答
```

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/include/pci_core.h`、`core/pci_core.c` | 可选回调 `vdev_baraddr`，在 `bar_decode` 里调用；`bars_retry`（D6） |
| `devicemodel/hw/ivshmem.c`、`include/ivshmem.h`（新） | ivshmem-plain 设备、`ivshmem_counts` |
| `devicemodel/core/main.c` | `--ivshmem NAME[,SIZE]`，第一个空 PCI 槽，退出时的计数行 |
| `Makefile` | `pci_core.c`、`hostbridge.c`、`ivshmem.c` 移进两个 arch 共用的 `DM_CORE_SRCS`；`ivshmem_test` 进 `host-test` |
| `guest/resource_peek/resource_peek.c`（新） | VM2 的 gate 工具：mmap sysfs resource 文件，单条 LDR/STR（asm）读写 4/8 字节 |
| `tests/host/ivshmem_test.c`（新）、`tests/host/pci_core_test.c` | 见“验证” |
| `tests/run_linux_xvm_test.py` | DM-016 的往返；DM-012 的枚举检查改为两台设备 |
| `tests/linux-gate.sha256` | 第 2 行（initramfs：新 `/hyper-dm`，VM2 的 initrd 多 `/resource_peek`） |
| `NOTICE` | `vdev_baraddr` 来自 bhyve；ivshmem 的接口照抄 ACRN |

## 不做

- 直接映射 BAR2（方案 A）：H-284。
- 门铃、中断、MSI-X、IVPosition 的 peer ID、ivshmem-doorbell / ivshmem server：plain 不需要；ARM 总线没有 MSI。
- ACRN 的 hv-land（`hv:/` 前缀，hypervisor 静态预留的共享内存）：票里明确不做 hypervisor 静态 IPC 预留。
- 两个 DM 启动的 VM 之间共享：这套配置只有一个 DM 启动的 VM，gate 证明 VM2 与 Service VM 之间的共享；第二个 VM 用同名对象即可共享（host 测试里两台设备共用一个对象）。
- 子系统 ID（ACRN 填 Intel 的 0x8086 和 region id）、`vdev_deinit`、多个 `--ivshmem`。
- x86 的 Linux gate（AMD 跟进票）；真板。

## 验证

- **host**（`make host-test`）：
  - `ivshmem_test`：12 种坏选项（空名、带 `/`、4095、0x800、0x3000、1 GiB、0、负数、尾巴、空大小、溢出）都是 `-EINVAL`，没建对象、
    没占槽；512 MiB 在 ARM 窗口里 `-ENOSPC` 且没建对象。默认 1 MiB、由 DM 创建；ID、class、revision、header、INTLINE/PIN、命令寄存器；
    BAR0–5 的 sizing 掩码（`0xFFFFFF00`、0、`0xFFF00004`、`0xFFFFFFFF`、0、0）。BAR0 寄存器读值与写无效。BAR2 由测试里的对端 mmap
    （扮演 Service VM）写入、经范围表按 1/2/4/8 字节读出（首尾两个字），guest 的 1/4/8 字节写落到对端；BAR2 之外没人解码。
    不对齐、宽度 3/16、越界、回绕的偏移读全 1、写不改内存，`refused` 计 11 次；guest 把 BAR2 搬到 `0x2000_0000` 后只在新地址应答，
    MEMEN 关时都不应答；同名对象大小不同被拒，相同则第二台设备看到同一块内存。
  - `pci_core_test` 的 `baraddr()`：分配时依次报 BAR0、BAR2；sizing 写不报；搬动报“旧地址关、新地址开”；MEMEN 关报两个 BAR 关，
    关着时搬动不报，再开报两个新位置；搬到别的 BAR 上只报“关”不报“开”；挡路的 BAR 搬走、或挡路的设备关掉解码后，输掉重叠的 BAR
    登记上并报“开”；`init_pci` 拆总线报“关”。`ivshmem_test` 还按 Linux 的顺序重放一次重新分配（D6）：BAR2 先输掉重叠，BAR0 搬走后在原处读到数据。
- **Linux gate**（`make test-linux LINUX_INITRD=build/gate/initramfs.cpio.gz`）：VM0 先在 tmpfs 的 `/dev/shm/hyper-shm` 里放 1 MiB、
  开头是 `HYPERSHM`；DM 用 `--ivshmem hyper-shm,0x100000` 启动 VM2。VM2：`lspci` 有 `00:01.0 Class 0500: 1af4:1110`；sysfs 的
  vendor/device/class；`resource` 里 BAR0 256 B、BAR1 空、BAR2 1 MiB 且带 `IORESOURCE_MEM_64`；`resource0` 的四个寄存器
  `0/0/0/0xffffffff`；`resource2` 读出 `HYPE`、`RSHM` 与 8 字节的 `HYPERSHM`；VM0 在 VM2 运行中写入 `LIVE`，VM2 读到；VM2 写
  4 字节 `0xc0ffee02`（最后一个字）和 8 字节 `0x1122334455667788`，VM0 用 `od` 读回；DM 日志最后一行 `BAR2 at` 等于 sysfs 的 BAR2 起点；
  VM2 重启后应答还在；DM 退出时 `reads 6 writes 3 refused 0`，`unhandled` 仍只有 DM-012 那一次。
- **变异**：见“结果”。

## 结果

全部在 rebase 到 develop `aa5d094`（H-191 合入后）的分支上跑。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`ivshmem PASS (51 assertions)`，`pci_core PASS (136 assertions)`，`pci_ecam PASS (56)`，`pci_conf1 PASS (107)`，`virtio_pci PASS (148)` |
| feat 提交单独 | `git archive` 到空目录：`make host-test`、`make dm`、`make dm-x86` 退出码都是 0 |
| `make test`（4 项静态检查 + QEMU 场景） | 退出码 0（44 个 `ALL PASS`）；唯一的 `FAIL:` 行是 pause-fault 故意的负面预言 |
| `make test-linux LINUX_INITRD=build/gate/initramfs.cpio.gz` | 退出码 0（`Linux XVM PASS`），见下 |
| `make dm-x86` | 退出码 0（`x86_64-linux-gnu-gcc`） |

Linux gate 的本票输出：

```
DM-016: VM2 ivshmem 00:01.0 1af4:1110 class 0500, BAR0 256 B, BAR2 1 MiB 64-bit at 0x10000000 (9 decode lines); registers 0/0/0, doorbell all ones; read the Service VM's HYPERSHM (4 and 8 bytes) and a live LIVE; its 4- and 8-byte replies read back in /dev/shm/hyper-shm
DM-016: after VM2's reboot its reply was still there; vm2 ivshmem reads 6 writes 3 refused 0
```

VM2 的 Linux 把 BAR2 从 DM 分的 `0x1010_0000` 挪到 `0x1000_0000`、BAR0 挪到 `0x1010_0000`（`BAR 2 [mem 0x10000000-0x100fffff 64bit]: assigned`），
DM 日志里先有一行 `BAR2 at 0x10000000 not decoded: File exists`，BAR0 搬走后是 `BAR2 at 0x10000000`。第一次修好断言后的 gate 正是在这里失败的
（`resource2` 读出 `0xffffffff`，D6），那一轮就是“去掉重试”的 gate 级变异。前一轮失败是 gate 自己的问题：busybox `lspci` 不按 BDF 排序，
改成 `lspci | sort`。

**变异**（副本或临时改动，判定后恢复）：

| 变异 | 结果 |
|---|---|
| `mem_ok` 去掉范围检查 | 被抓（`ivshmem_test` 越界访问段错误，退出 139） |
| `mem_ok` 去掉对齐检查 / 去掉宽度检查 | 各自被抓（断言） |
| 范围检查改成 `off + size <= size`（可回绕） | 存活：前面的 `off < size` 已挡住回绕，等价变异 |
| 去掉“2 的幂” / 去掉下限 | 各自被抓（坏尺寸被接受后测试崩溃，退出 135） |
| 去掉上限 | 被抓（1 GiB 回 `-ENOSPC` 而不是 `-EINVAL`） |
| 去掉名字里 `/` 的检查 | 存活：glibc 的 `shm_open` 对内嵌 `/` 自己回 `EINVAL`；保留这项检查是为了在分配 BAR 之前就拒绝、不依赖 libc |
| 去掉已存在对象的大小核对 | 被抓（段错误，139） |
| IVPosition 读全 1 / BAR2 改成 32 位 / 丢弃 4 字节写 | 各自被抓 |
| 先开 shm 再分配 BAR | 被抓（512 MiB 留下对象后崩溃，139） |
| `bar_decode` 不调 `vdev_baraddr` / 解除前就报“开” | 各自被抓（`pci_core_test`） |
| 搬动后不重试 / `bars_retry` 什么都不做 | 各自被 `pci_core_test` 与 `ivshmem_test` 都抓住 |
| 关解码后不重试 | `pci_core_test` 抓住；`ivshmem_test` 不走这条路，存活 |
| gate：DM 丢弃 BAR2 的 4 字节写（私有 initramfs，临时换第 2 行 sha） | 被抓：`make test-linux` 退出码 2，Service VM 读回 `['00000000', '0000000000000000']`（4 字节与 8 字节的两半都丢了） |

**已知缺口**：
- BAR2 陷入而不是映射（D1）：每次访问一次 io_req 往返，原子指令无效。**触发**：吞吐或原子需求 → H-284。
- guest 复位不复位 PCI 配置空间（DM-012 的缺口仍在）：gate 证明 VM2 重启后 Linux 重新枚举、仍能读到共享内存。**触发**：出现依赖复位值的设备或驱动。
- x86 只编译，没有 Linux gate。**触发**：AMD 跟进票。
- 重叠中的 BAR 每次重试失败都会再打一行 `not decoded`。**触发**：日志噪音成为问题时，只在状态变化时打印。
- 没有在真板上跑过。
