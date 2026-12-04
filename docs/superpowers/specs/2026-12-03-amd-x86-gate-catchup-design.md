# AMD 跟进：x86 Linux gate 覆盖 virtio-rnd、ivshmem 与 trace/log 收集器（HSM ABI 1.5 → 1.6）

**状态**：实现完成、自测通过，待关卡②（架构师）。分支已 rebase 到 develop `5f6dac3`（H-190 合入后）。
**Linear**：H-285（DM-019 / DM-016 / HSM-011 的 AMD 跟进）。
**架构覆盖**：AMD（x86 SVM）。不涉及 Intel/VMX。
**时间盒**：1 天（12-03）。到期没做完的记成已知缺口。
**风险**：R1。不改 hypervisor、HSM、DM 的产品代码；改的是 x86 guest 内核配置片段、镜像配方、gate 脚本、gate 工具
`guest/resource_peek` 的 x86 分支，并重钉 `tests/x86-linux-gate.sha256`。

## 现状（`grep` 核实）

- **三张 ARM 票都把 x86 gate 记成跟进**：DM-019 spec“不做”（x86 配置没有 `HW_RANDOM_VIRTIO`、要重建 bzImage），
  DM-016 spec“不做”（x86 只编译），HSM-011 spec“不做”（`build.sh` 已拷 `hsm_main.c`、`hsm_trace.c`，已把
  `make hyper-trace-x86` 装成 `/bin/hyper-trace`，但没重建镜像；`run_x86_linux_test.py` 仍断言 `version 1.3`）。
- **`build.sh`**：hsm 源文件清单已是 H-191 的两个文件，收集器已装，不用改；缺的只有 VM2 访问 BAR 的工具。
- **H-190（ioeventfd/irqfd）先于本票合入 develop**：HSM 与 hypervisor 的 minor 都升到 6，`hsm.ko` 多了 `hsm_eventfd.c`，`build.sh` 的拷贝清单
  由它改好。ioeventfd 只接在 arm64 的 virtio-mmio 上，x86 的 `virtio_pci.c` 没动；所以对 x86 gate 的影响只有版本号。本分支 rebase 到
  合入后的 develop，镜像在 rebase 后的树上重建。
- **x86 guest 配置**：钉住的 `x86-linux-gate/linux-build/.config` 里 `HW_RANDOM=y`（x86_64_defconfig 带来），
  `HW_RANDOM_VIRTIO` 未设；`TMPFS`、`SHMEM`、`PCI`、`SYSFS` 都有。
- **DM 的 x86 槽位**：virtio-pci 从 slot 1 起按 console、disk、rng 排（`main.c` 的 `next_where`），ivshmem 取其后第一个空槽，
  即 slot 4，名字 `ivshmem-pci-4`。`virtio_pci.c` 的 `class_of` 对 rng 给 `0xFF0000`；INTA 走 GSI 16 + slot % 4，rng 是 GSI 19。
- **x86 的 MMIO 解码**（`arch/x86/common/instr_emul.c`）：DM 拉起的 VM 访问不归本地总线的 GPA 时，`x86_exit_mmio` 取指、解码，
  经 `x86_mmio_forward` 转给 DM。解码表只有 MOV（`88/89/8A/8B/A1/A3/C6/C7`）、MOVZX/MOVSX 与 STOS，带 REX.W 的 8 字节 MOV 也支持；
  其余（SUB、CMP、TEST、XCHG、MOVS……）停住 vCPU。`resource_peek.c` 只有 arm64 的 LDR/STR 内联汇编，x86 编不过。
- **x86 的 trace 探针**（`grep -rn trace_2l hypervisor`）：只有两处会在 x86 上发事件——`svm.c` 的退出分发
  `TRACE_VM_EXIT(EXITCODE, RIP)` 与通用的 `hypercall_dispatch` 的 `TRACE_VMEXIT_VMCALL(vmid, 调用号)`。
  `TRACE_VMEXIT_EXTERNAL_INTERRUPT` 只在 arm64 的 `el2_irq_handler` 里；x86 上物理中断表现为退出码 `SVM_EXIT_INTR`（0x60）的
  `TRACE_VM_EXIT`。所以票面写的“三种事件”在 x86 上是**两种事件**。
- **pCPU 数**：x86 板子 6 个（`board.mk`），VM0 在 0–1、VM1 在 2–3、VM2 在 4–5。`sbuf.c` 与 `print.c` 是通用代码，
  x86 的 `cpu_arch_map_ram_slot` 直接返回恒等映射的地址（HV-032 spec）。

## 决定

### D1 只给 gate 补检查，不加功能

- x86 配置片段加 `CONFIG_HW_RANDOM=y`、`CONFIG_HW_RANDOM_VIRTIO=y`。内建而不是模块：x86 镜像整个重建，内建不用往 initramfs 放 `.ko`；
  `olddefconfig` 带出的其余 `HW_RANDOM_*` 与原来一样（只有已有的 `VIA=y`），VM0/VM1 没有 PCI（`pci=off`），不受影响。
- `resource_peek.c` 加 x86_64 分支：每次访问一条 `movl`/`movq`（`8B /r`、`89 /r`，`[reg]` 寻址），都是解码表里的形式；
  用内联汇编，理由与 arm64 相同——不让编译器挑别的指令。`build.sh` 把它编进 `/resource_peek`（VM2 的 initramfs 也有）。
- `run_x86_linux_test.py`：版本期望 1.3 → 1.6（票面写 1.5，H-190 合入后是 1.6）；DM 加 `--vrnd --ivshmem hyper-shm,0x100000`；加三组检查（见“验证”）。
  `run_x86_dm_test.py`（`make test-x86-dm`）不加设备，只因共用镜像而回归。

### D2 x86 上的 trace 检查按两种事件写

照 arm64 的检查，但事件集合是 `{0x10, 0x10012}`；arm64 的“外部中断”在 x86 上对应退出码 0x60，gate 要求整个文件里出现这个退出码，
退出码不超过 `SVM_EXIT_NPF`（0x400），hypercall 的 vmid < 3。给 x86 补一个 `TRACE_VMEXIT_EXTERNAL_INTERRUPT` 探针是新功能，不在本票
（“不做”）。整个文件的 (事件, e) 去重集合在 guest 里用 `od -tx8 | awk | sort -u` 算出，串口上只传几十行。

### D3 GoF 对照

没有新结构。复用 arm64 gate 的检查写法与 `trace_format.parse`、`hex_records`（从 `run_linux_xvm_test` 导入，和 `Qemu` 一样）；
`resource_peek` 按架构选指令用两组宏，不另起文件或抽象。放弃：给 x86 另写一个 peek 工具（重复 arm64 的参数解析与边界检查）。

## 不做

- x86 的 `TRACE_VMEXIT_EXTERNAL_INTERRUPT` 探针（新功能）。**触发**：需要在 x86 上区分“退出时处理的中断”与“空闲时收到的中断”，
  或要让 x86 与 arm64 的 trace 事件集合一致时，在 x86 的中断入口加一行 `trace_2l`。
- `rmmod hsm` / 重新加载的检查（arm64 gate 有）：票面只要求收集；卸载路径是通用代码，arm64 gate 已覆盖。
- ivshmem 在 VM2 重启后的检查：x86 gate 的 VM2 不重启（只关机）。
- 任何 Intel/VMX 内容。
- H-190 的 `/hsm_test 0 iofd` 检查搬到 x86：ioeventfd 在 x86 没有 DM 侧的使用者（`virtio_pci.c` 未接），属于 H-190 的 AMD 跟进。

## 验证

- `make host-test`。
- `make test-x86`（9 个 x86 expect 场景 + 直通）：hypervisor 没改，回归。
- `make test-x86-linux X86_LINUX_IMAGE=… X86_LINUX_INITRD=…`（本票镜像）：
  - VM0 装 `hsm.ko` 后 dmesg 有 `hsm: trace/log buffers on 6 pCPUs`，`/dev` 下正好 `acrn_hvlog_0..5`、`acrn_trace_0..5`；`/hsm_test 0` 报 `version 1.6`。
  - VM2 内核日志有 `00:03.0 [1af4:1044] class 0xff0000` 与 `00:04.0 [1af4:1110] class 0x050000`。
  - **virtio-rng**：`rng_current` 是 `virtio_rng.N`；两次 4 KiB `/dev/hwrng`：都满长、不同、第一次至少 200 种字节值；GSI 19 的 `virtio2`
    中断计数 > 0；DM 退出行 `rng bytes ≥ 8192 refused 0`。
  - **ivshmem**：sysfs 的 ID、class、BAR0 256 B、BAR2 1 MiB 且 64 位；BAR0 四个寄存器 `0/0/0/0xffffffff`；BAR2 读出 Service VM 预置的
    `HYPE`、`RSHM`、8 字节 `HYPERSHM`；VM0 在 VM2 运行中写 `LIVE`，VM2 读到；VM2 写 4 字节 `0xc0ffee02`（最后一个字）与 8 字节
    `0x1122334455667788`，VM0 用 `od` 读回；DM 最后一行 `ivshmem-pci-4 BAR2 at` 等于 sysfs 的 BAR2 起点；DM 退出行 `reads 5 writes 3 refused 0`。
  - **trace**：VM1、VM2 停在 shell 时 `hyper-trace 2` 读 6 个 trace 设备，每个条目数 > 0；每个文件前、后 64 条经 `trace_format.parse`
    （事件、pCPU、tsc 不倒退、长度是 32 的倍数）；D2 的事件与退出码集合。
  - **log**：VM2 启动前后台跑 log 收集器，关机后 SIGTERM，6 个读者都报告；log 里有
    `[<us>us][cpu=4|5][sev=5][seq=<n>]:[hv] SVM: VM2 power-off (S5) - stopping all vCPUs`。
- `make test-x86-dm`（同一镜像）：回归。
- `make test`：不跑。没有改 hypervisor、DM、HSM 或 arm64 gate；`resource_peek.c` 的 arm64 分支只把同样的指令字符串换成宏，
  用 arm64 交叉编译器对照了反汇编（见“结果”）。
- **变异**：DM 从 `/dev/zero` 供熵；ivshmem 丢弃 4 字节写；HSM 登记的环头被写坏（收集器应拒绝）；各跑一次 gate，跑完恢复。

## 结果

最终一轮全部在 rebase 到 develop `5f6dac3` 的分支上、用 rebase 后重建的镜像跑（2026-12-03，TCG，`/dev/kvm` 不可用）。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0 |
| `make test-x86-linux`（本票镜像） | 退出码 0，`x86 Linux PASS`；第一次运行即通过 |
| `make test-x86` | 退出码 0，9 个 `x86 test: PASS` |
| `make test-x86-dm`（同一镜像） | 退出码 0，`x86 DM PASS` |
| `make test` | 未跑（见“验证”：没有改共用代码或 arm64 侧） |
| `resource_peek.c` 的 arm64 分支 | 改前、改后用 `aarch64-none-linux-gnu-gcc -O2` 编出的目标文件反汇编逐字节相同；x86 版的 4 条访问编成 `8b 00`、`48 8b 10`、`41 89 04 24`、`49 89 04 24`（MOV，`[reg]` 寻址，r12 带 SIB） |

本票的 gate 输出：

```
HSM-011/AMD: trace pCPU0 8301, pCPU1 7951, pCPU2 4116, pCPU3 4117, pCPU4 4149, pCPU5 4118 entries in 2 s; first/last 64 per pCPU well-formed, monotonic; events 0x10 0x10012, exit codes 0x60 0x64 0x72 0x78 0x7b 0x7c 0x81 0x400
HSM-011/AMD: log [94572501us][cpu=4][sev=5][seq=259]:[hv] SVM: VM2 power-off (S5) - stopping all vCPUs
DM-019/AMD: VM2 hwrng virtio_rng.0 (virtio-pci 00:03.0, GSI 19), two 4 KiB reads differ, 256 distinct byte values; vm2 rng bytes 8896 refused 0
DM-016/AMD: VM2 ivshmem 00:04.0 1af4:1110 class 0500, BAR0 256 B, BAR2 1 MiB 64-bit at 0xc0100000; registers 0/0/0, doorbell all ones; read HYPERSHM (4 and 8 bytes) and a live LIVE; its 4- and 8-byte replies read back in /dev/shm/hyper-shm; vm2 ivshmem reads 5 writes 3 refused 0
```

x86 上 VM2 的 Linux 不重新分配 BAR：BAR2 留在 DM 分的 `0xc0100000`，DM 日志只有一行 `BAR2 at`。

**镜像**（私有输出目录 `~/Music/virtual/x86-linux-gate-h285/`，合入后由架构师装到 `x86-linux-gate/`）：

| 文件 | sha256 | 变化 |
|---|---|---|
| `bzImage` | `9d2e54e0dee5fa173c33c32a1fa96cc3ca41607f3986b3f700b9e11b5ee53869` | 内建 `HW_RANDOM_VIRTIO` |
| `initramfs.cpio.gz` | `b4827d56c9d9b899d172e4cc8c3a601475dac204132fb4c0e5e53b00d519f42a` | 新 `hsm.ko`（三个源文件，ABI 1.6）、新 `hyper-dm`、`/resource_peek`；`/guest/` 里 VM2 的 bzImage 与 initramfs 同步 |

rebase 前那一轮（`hsm.ko` 报 1.5）的 `make test-x86-linux` 与 `make test-x86` 也都是退出码 0；rebase 只换了 initramfs（bzImage 没有重链，哈希不变）。

**变异**（rebase 前的镜像上做：只换 initramfs 里的一个文件，按 `build.sh` 的方式重新打包，直接跑 `run_x86_linux_test.py`；源文件跑完恢复，
恢复后编出的 `hyper-dm` 与镜像里的逐字节相同）：

| 变异 | 结果 |
|---|---|
| DM 从 `/dev/zero` 供熵 | 被抓：退出码 1，`['virtio_rng.0', '4096', 'same', '1']` |
| ivshmem 丢弃 4 字节写（8 字节写在核心里拆成两个 4 字节，也丢） | 被抓：退出码 1，Service VM 读回 `['00000000', '0000000000000000']` |
| HSM 登记后把 pCPU1 trace 环的 head 写成 8（未对齐） | 被抓：退出码 1，收集器报 `acrn_trace_1: corrupt ring (head 8 tail 0 size 131008), stopped`，以非零状态退出 |

**flake**：没有遇到。H-260（两个 Linux VM 在同一 pCPU 上交替时 TCG 崩溃）没有出现：x86 板子上三个 VM 各占自己的 pCPU。

**已知缺口**：
- x86 没有 `TRACE_VMEXIT_EXTERNAL_INTERRUPT` 探针（见“不做”）。
- H-190 的 ioeventfd 检查没有搬到 x86（见“不做”）。
- 没有在真机上跑过。

**时间盒**：1 天内完成。
