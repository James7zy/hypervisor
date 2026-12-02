# DM-002/AMD：DM 装载 x86 bzImage 并拉起 VM2

**状态**：gate ① 通过（approve with changes，已并入，见文末）。
**Linear**：H-264（父票 DM-002）。**时间盒**：半天；超出部分记为已知缺口，转出口票 HV-056（H-269）。

## 目标

x86 Service VM（VM0）里的用户态 DM 创建 VM2，把 bzImage 和 initramfs 装进 DM 提供的 128 MB RAM，写好 `boot_params`、命令行和入口寄存器，按 32 位启动协议进入。验收是 VM2 开始启动并打印内核日志；完整的 shell 和检查项属于出口票。

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/core/launch.c` | 只留下与架构无关的部分：创建、销毁、读文件、`launch_boot` 循环。`launch_boot` 改为调用 `guest_check` / `guest_load` |
| `devicemodel/arch/arm64/launch.c`（新） | 从 `core/launch.c` 原样搬来：AArch64 小 guest、`launch_test`、`image_check`，以及原来的装载函数（改名 `guest_load`）和前置检查（`guest_check`） |
| `devicemodel/arch/x86/launch.c`（新） | x86 的 `guest_check` / `guest_load`；`launch_test` 返回 `-EOPNOTSUPP` |
| `devicemodel/include/launch.h` | 声明两个架构钩子和 core 导出给架构一侧的 5 个辅助函数 |
| `devicemodel/core/main.c` | virtio-mmio 设备选项只在布局有 `GUEST_VIRTIO_BASE` 时编译；x86 遇到它们就报错退出 |
| `hypervisor/arch/x86/board/qemu_pc/board.h`、`hypervisor/common/vm/vm_configs.c` | `BOARD_DM_VM_ENTRY` = 16 MB，作为 x86 上 `vm_configs[2].entry`；arm64 不变 |
| `Makefile` | `dm-x86` 目标（不需要 `.config` 和 arm64 交叉编译器）；`dm` 与 host 测试的源文件表加上 `arch/arm64/launch.c`；新 host 测试 |
| `tests/host/dm_x86_load_test.c`（新）、`tests/host/x86_guest_layout_test.c` | DM 侧装载的 host 测试；layout 测试加 `GUEST_KERNEL == BOARD_DM_VM_ENTRY` |
| `tests/x86/linux/build.sh`、`tests/x86-linux-gate.sha256`、`tests/run_x86_linux_test.py` | 镜像里放 DM 和 VM2 的镜像；重新钉 sha256；gate 加一步 |
| `docs/adr/0042-…`、`docs/reference/x86/architecture-x86.md` | 修订与说明 |

## 模块关系

```mermaid
flowchart LR
    main["core/main.c<br/>选项、设备"] --> boot["core/launch.c<br/>launch_boot 循环"]
    boot -->|guest_check / guest_load| arm["arch/arm64/launch.c<br/>Image + 设备树"]
    boot -->|guest_check / guest_load| x86["arch/x86/launch.c<br/>bzImage + boot_params"]
    arm --> fdt["arch/arm64/fdt.c"]
    x86 --> xb["hypervisor/arch/x86/guest/x86_boot.c<br/>原文件编进 DM"]
    boot --> api["core/vmmapi.c → HSM ioctl"]
    note["每个 DM 二进制只链接一个 arch/ 目录"] -.- boot
```

## 启动顺序

```mermaid
sequenceDiagram
    participant DM as hyper-dm（VM0 用户态）
    participant HSM as HSM（VM0 内核）
    participant HV as hypervisor
    participant G as VM2
    DM->>HSM: CREATE_VM、SET_MEMSEG（DM 的 128 MB）
    HSM->>HV: VMMCALL
    HV->>HV: vcpu_arch_reset：RIP = 16 MB，RSI = 0x10000，CS/DS 平坦，CR0.PE = 1（复位时 VM_RESET 再做一次）
    DM->>DM: guest_load：bzImage → 64 MB，initramfs → 96 MB
    DM->>DM: x86_boot_build：内核拷到 16 MB，boot_params、命令行、ACPI、e820
    DM->>HSM: START_VM
    HSM->>HV: VMMCALL
    HV->>G: 从 16 MB 运行
    G-->>HV: COM1 输出（[vm2] 内核日志）
    DM->>HSM: SIGINT 后：PAUSE、等静默、DESTROY
```

## 决定

### D1 `x86_boot_build` 原文件编进 DM

- DM 直接编译 `hypervisor/arch/x86/guest/x86_boot.c`，不拷贝，也不抽库。它本来就是纯函数（ADR-0042），host 测试也编译这个文件。
- 它的 `<types.h>` 用 `-idirafter hypervisor/include` 找到：libc 的头文件先被搜索，所以 `hypervisor/include` 里的 `sched.h` 之类不会遮住 libc 的同名头文件。host 测试用的是 `-I`，那是已有的做法，本票不动。
- 这是 ADR-0039“DM 与 hypervisor 两边不共享头文件”的例外，记在 ADR-0042 的修订里。代价是耦合：`x86_boot.c` 只能包含 `<types.h>`（`x86_boot.h` 里写明）；它一改，DM 就要重编，x86 镜像就要重新钉。`host-test` 也用 host 编译器构建 `dm-x86`，这样 DM 侧的编译错误不必等到重建镜像才暴露（gate ① F5）。
- 默认命令行只有一份：`x86_boot.h` 的 `X86_BOOT_LINUX_CMDLINE`，`svm.c` 和 DM 都用它（gate ① F3）。
- 放弃的方案：
  - 拷贝一份：两份会漂移；
  - 抽成库：为一个文件引入新的构建结构，不值得。

### D2 架构接缝：链接期选择的 Strategy

- GoF 对照：
  - `launch_boot` 是 Template Method 的骨架；
  - `guest_check` / `guest_load` 是由链接期选定的 Strategy，与 hypervisor 的 `arch/` 拆分以及 DM 已有的 `arch/arm64/fdt.c` 是同一种形态。
- 一个 DM 二进制只对应一个架构，所以不需要函数指针表（ops 结构）：多一层间接，却没有第二个实现可选。也不在 `core/launch.c` 里写 `#ifdef`。
- arm64 的代码原样搬进 `arch/arm64/launch.c`，只改了名字：
  - `load_guest` 改为 `guest_load`；
  - 前置检查改为 `guest_check`；
  - core 的 `addr_ok`、`now`、`load_file` 加上 `launch_` 前缀后导出。
- `--launch-test` 的小 guest 是 AArch64 指令，所以只属于 arm64，x86 返回 `-EOPNOTSUPP`。
- `main.c` 的 virtio-mmio 设备选项用 `#ifdef GUEST_VIRTIO_BASE` 包住。这是 DM 里唯一一处按架构的条件编译，键在布局宏上，不在架构宏上。到 DM-006/AMD 引入 virtio-pci 时再重画。

### D3 vCPU 初始状态来自配置，不加 hypercall

- `vcpu_arch_reset` 已经设好以下状态，所以 DM 不需要任何新接口：
  - RIP = `cfg->entry`，RSI = `cfg->arch.bootinfo_ipa`；
  - CS/DS 是平坦段，`CR0.PE` = 1。
- x86 上 `vm_configs[2].entry` 原来是 0（DM-004/AMD 的 gate ② 发现），改为 `BOARD_DM_VM_ENTRY` = 16 MB。arm64 不定义这个宏，仍然用 RAM 起点。
- `x86_guest_layout_test` 加一项 `GUEST_KERNEL == BOARD_DM_VM_ENTRY`，与已有的 `GUEST_BOOT_PARAMS == BOARD_LINUX_DTB_IPA` 一起，把入口两项都钉住。
- 放弃“经 HSM 设寄存器”的 hypercall：今天 HSM 不能设置 vCPU 寄存器（`vm_configs.c` 的 `ponytail:` 记着）。等需要按 guest 改入口时再加。

### D4 命令行、TSC 和 ACPI

- 默认命令行就是静态 Linux VM 那一行（`X86_BOOT_LINUX_CMDLINE`），带 `reboot=acpi`（ADR-0042）：guest 重启时写 0xCF9，hypervisor 再通知 DM。`--bootargs` 整行替换它，与 arm64 相同。
- `tsc_early_khz=`：DM 从 Service VM 自己的 `/proc/cmdline` 读出 hypervisor 给 VM0 的值，再交给 `x86_boot_build`。
  - 取最后一个完整的 `tsc_early_khz=` 记号，与 Linux 相同。
  - 今天所有 VM 共用宿主的 TSC 频率。读不到时 DM 打印一行并以 `-ENODEV` 失败：没有 PIT，guest 无法自己校准 TSC（HV-054；gate ① F2 把原来的“让 guest 自己校准”改成了失败）。
  - `shortcut:`：等某个 VM 的频率可能与 VM0 不同，改为向 hypervisor 询问（hypercall 或 CPUID 叶）。
- VM2 不带 HSM 设备（`upcall_gsi` = 0），ACPI 表就是 `x86_boot_build` 给静态 VM 的 HW-reduced 那套。`PCI0` 和 `_S5` 属于 DM-014/AMD。
- `initrd_size` 用文件的实际长度。静态 VM 用的是 32 MB 的固定窗口，DM 知道真实长度。

### D5 镜像与 gate

- `tests/x86/linux/build.sh` 改动：
  - 调用 `make dm-x86` 生成 `/bin/hyper-dm`；
  - 先打包出 VM2 用的 initramfs（不含 `/guest`），再把它和 bzImage 放进 `/guest/`，打包出 VM0 的 initramfs（约 10 MB，在 32 MB 窗口内）；
  - rootfs 加上 `/tmp`。
- `make dm-x86` 加入不需要 `.config` 和编译器检查的目标表（与 `host-test`、`hsm` 相同）。这样构建镜像不需要 arm64 工具链。
- gate 在 VM1 复位之后加一步，在 VM0 里运行：

  ```
  hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz &
  ```

  然后检查：
  - hypervisor 打印 `launching VMID=3 entry=0x1000000`；
  - 有 `[vm2]` 的内核日志（`Linux version`）；
  - VM2 的 `/init` 打印 `x86 guest up: 2 cpu`；
  - SIGINT 之后在同一个 shell 里 `wait` DM，退出码为 0，日志里有 `started … ramdisk … bytes` 和 `destroyed`；
  - `[vm2]` 的行里没有 `FORBIDDEN` 的内容；
  - `vm_list` 里 VM2 不再运行（halted 分不清销毁和暂停，真正的判据是 `destroyed`）。
- 结尾的检查也覆盖 VM2：transcript 里不能出现 `Kernel panic|[hv] BUG|parked|EXCEPTION`。

## 验证

- `dm_x86_load_test`（33 项），在 128 MB 缓冲区上跑真实的 `launch_load_file` 和 `x86_boot_build`：
  - `cmdline_tsc_khz`：完整记号、取最后一个、不认前缀；
  - `guest_check` 的 4 种情况，以及 `launch_test` 返回 `-EOPNOTSUPP`；
  - 内核、initramfs 和 `boot_params` 的位置，默认命令行（含 `reboot=acpi` 和 Service VM 的 TSC 值），`--bootargs` 替换后的命令行，没有 ramdisk 的情况，`span` 等于 `init_size`；
  - 7 种失败：没有 TSC 值、文件不存在、内核超过槽位、不是 bzImage、工作区压到 initramfs、ramdisk 超过 RAM、命令行太长，各自映射到对应的 errno。
- `make test-x86-linux` 连跑 3 次绿（gate ① 修改之后、两个镜像都重建重钉之后）：
  - VM2 的 e820 与 DM-004/AMD 的布局一致，RSDP 在 0xE0000；
  - 2 个处理器上线，initramfs 解包，`/init` 打印 `x86 guest up: 2 cpu`；
  - DM 打印 `kernel 6292480 bytes (26157056 in memory)`，SIGINT 后退出码 0，打印 `destroyed`。
- `make test-linux` 连跑 3 次绿，跑的是换上新 `/hyper-dm` 的 arm64 镜像，证明搬动没有改变 arm64 的行为。另有搬动前后函数体逐字相同的比对（gate ①）。
- 回归：
  - gate ① 修改之前，整套各跑过一次：`make test`、`make test-linux` ×3、host-test、`test-x86` 7/7、`check-arch-boundary`、`test-x86-stub`、`test-x86-linux` ×3；
  - 修改之后重跑了受影响的部分：host-test、`test-x86` 7/7、`check-arch-boundary`、`test-x86-stub`。
  - `make test` 没有重跑：修改只动了 x86 的文件和 DM，arm64 hypervisor 没变。

## 不在本票

- ACPI 表的新内容（DM-014/AMD）；
- 端口 I/O 转发（DM-012/AMD）；
- virtio-pci（DM-006/AMD）；
- VM2 的 shell、`reboot` / `poweroff` 和 `/proc/iomem` 检查（HV-056）。
  - `launch_boot` 的复位循环在 x86 上已经可用：它重新读文件、重新跑 `x86_boot_build`。但本票不在 gate 里检查它。

## 已知限制

- `x86_boot_build` 不知道文件长度：`syssize` 超过文件的部分会从暂存区里读到旧数据。
  - 读取范围仍受 RAM 约束，只会坏掉这个 guest 自己的启动。静态 VM 也一样。
  - 文件来自 Service VM 的 root 用户。
- VM0 的 initramfs 从 1.6 MB 涨到约 10 MB。
- 两个 gate 镜像都带着 DM 二进制：`devicemodel/` 的任何改动都要重建并重新钉镜像，gate 才测得到；没有检查镜像里的 DM 与源码一致（arm64 早就如此）。
- `host-test` 构建 `dm-x86` 需要静态 libc（Ubuntu 的 `libc6-dev` 自带；Fedora 一类要装 glibc-static）。
- `x86_boot_build` 接受 `hend` ≤ 0x264 的头（协议 ≥ 2.12 的真实内核都 ≥ 0x268）：这时 `boot_params` 里没有 `init_size`，DM 打印的 `span` 为 0，Linux 用的工作区也与检查过的不同。静态 VM 早就如此，记为 x86_boot 的已知缺口，不在本票扩大范围（gate ② F1）。

## gate ① 评审（独立子代理，2026-12-02）

结论：**approve with changes**，风险 R1（DM、构建、gate），`vm_configs.c` 的入口一项为 R2。0 个阻断、1 个主要（证据）、6 个次要、若干 nit。评审者确认 arm64 搬动前后的函数体逐字相同。

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 主要 | 两个 gate 镜像都钉着 DM 二进制；`make test-linux` 跑的还是搬动前的 arm64 DM | arm64 initramfs 换上新 `/hyper-dm`，重钉第 2 行（devlog 记做法）；x86 镜像在修完后重建、重钉 |
| 2 | 次要 | 读不到 `tsc_early_khz=` 时“让 guest 自己校准”，但没有 PIT 校准不了 | 改为 `-ENODEV` 失败；取最后一个记号；解析函数单独测 |
| 3 | 次要 | 默认命令行在 `svm.c` 和 DM 各写一份 | 合成 `x86_boot.h` 的 `X86_BOOT_LINUX_CMDLINE` |
| 4 | 次要 | gate 停 DM 靠 `sleep 3`，与暂停（≤2 s）加销毁赛跑 | 同一 shell 里 `wait`，断言退出码 0；`[vm2]` 的行也查 `FORBIDDEN` |
| 5 | 次要 | x86 DM 只有 `build.sh` 编译，DM 侧编译错误要等重建镜像才暴露 | `host-test` 用 host 编译器构建 `dm-x86`；`x86_boot.h` 写明只能包含 `<types.h>` |
| 6 | 次要 | ADR-0042 修订没写它是 ADR-0039 的例外 | 补上例外与耦合 |
| 7 | 次要 | 验证一节把没跑的回归写成了已完成 | 改为实际结果（见“验证”） |
| 8 | nit | 时序图里 `vcpu_arch_reset` 位置错；“全仓唯一”说法不对；`arch/arm64/launch.c` 多余的 include；`main.c` 注释；D1 关于 host 测试的措辞 | 均已改 |

## gate ② 评审（独立子代理，2026-12-02）

结论：**approve with minor changes**，风险 R1。0 个阻断、0 个主要。评审者重建了三种 DM（host `cc`、`x86_64-linux-gnu-gcc`、arm64），`-Werror` 全过；对 x86 装载做了 8 个变异，测试抓到 7 个；排序比对确认 arm64 代码只有改名。

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 次要 | `hend` ≤ 0x264 的 bzImage 让 `span` 为 0；根子在 `x86_boot_build`，静态 VM 也一样 | 记入“已知限制”，不扩大本票 |
| 2 | 次要 | 默认命令行只查了一部分（变异存活） | 改为整行逐字比较 |
| 3 | 次要 | `host-test` 构建 `dm-x86` 需要静态 libc，并覆盖 `build/dm/hyper-dm-x86` | 接受：CI（ubuntu-24.04）有 `libc.a`，`build.sh` 每次自己重建；Makefile 注释和“已知限制”写明 |
| 4 | 次要 | 镜像带 DM 二进制，不只是 `x86_boot.c`，`devicemodel/` 的任何改动都要重建、重钉 | ADR-0042、`build.sh` 头注释、“已知限制”都放宽了说法 |
| 5 | nit | `cmdline_tsc_khz` 只把空格当分隔，接受 `123abc` | 接受：来源是 hypervisor 自己写的行 |
| 6 | nit | x86 拒绝 virtio 选项发生在打开 HSM 之后 | 接受：两条路径都 `vm_close`，行为正确 |
| 7 | nit | 搬动后续行没对齐，丢了一段注释 | 已改 |
| 8 | nit | 验证一节的断言数 | 已是 33 |

提交顺序按评审意见：`x86_boot.h` 的宏先于 DM 的 x86 一半；`launch.h` 里 x86 专用的两个声明随 x86 一半提交。
