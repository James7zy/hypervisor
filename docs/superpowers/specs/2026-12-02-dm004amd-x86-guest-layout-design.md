# DM-004/AMD：DM 创建的 x86 guest 的 GPA 布局，以及 Service VM 里的 io_req 共享页

> **归属**：[H-263](https://linear.app/jamestam/issue/H-263)（父票 DM-004，H-126），批次 AMD-DM。**状态**：设计已过 gate ①（approve with changes，已并入，见文末）。
> **前提**：ADR-0038（post-launched VM 的 RAM 来自 Service VM）、ADR-0039（ARM 的同名布局与对照测试）、ADR-0042（x86 的精简 ACPI 和 e820）。

## 现状

- arm64 的 DM 用 `devicemodel/arch/arm64/guest_layout.h` 描述 VM2 的 IPA 布局：RAM 窗口、内核 / DTB / initrd 的位置、设备窗口。hypervisor 那边也定义的值，由 host 测试逐项对照（ADR-0039）。
- x86 的 VM2：`vm_configs[2]` 在 x86 板子上是 `mem_base = 0`、`mem_size = BOARD_DM_VM_RAM_SIZE`（128 MB）。hypervisor 只允许 DM 把 RAM 映射在这个窗口里（`mem_region_locked`）。
- x86 的静态 Linux VM 由 `x86_boot_build` 布局：
  - e820 三段：低端 RAM、BIOS 洞、1 MB 以上 RAM；
  - boot_params 在 0x10000，命令行在 0x20000，ACPI 表在 0xE0000，内核在 16 MB；
  - 镜像暂存在 64 MB（bzImage）和 128 MB（initramfs）。这是为 256 MB 的静态 VM 定的，128 MB 的 VM2 放不下 128 MB 处的 initramfs。
- **io_req 共享页在 x86 上没有位置**：
  - arm64 把每个 VM 的 io_req 页映射进 Service VM 的 Stage-2（`BOARD_IO_REQ_IPA`），并设置 `io_req_base_ipa`；`HC_IO_REQ_PAGE` 按它回答。
  - x86 的 `io_req_base_ipa` 是 0，HSM 的 `IO_REQ_START` 在 x86 上得到 `-ENODEV`。

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/arch/x86/guest_layout.h`（新） | D1 的布局常量 |
| `hypervisor/arch/x86/board/qemu_pc/board.h` | `BOARD_IO_REQ_IPA`；去掉 DM-VM 值的“placeholder”说法 |
| `hypervisor/arch/x86/svm/svm.c` | D3：VM0 的 io_req 页映射、`io_req_base_ipa`、编译期检查 |
| `hypervisor/common/vm/vm_configs.c` | `[2]` 的注释加上 x86 的布局与对照测试 |
| `tests/host/x86_guest_layout_test.c`（新）、`Makefile` | D4 的 host 测试，并入 `host-test` |
| `tests/run_x86_linux_test.py` | D4 的 `/hsm_test 0` 与 `stop` |
| `docs/adr/0042-…`、`docs/reference/x86/architecture-x86.md` | 修订与说明 |

## 决定

### D1：`devicemodel/arch/x86/guest_layout.h`，值与 ADR-0042 一致，只加 VM2 自己的部分

```mermaid
flowchart TB
    subgraph VM2["VM2 的 GPA（DM 创建，128 MB RAM）"]
        direction TB
        A["0 – 0x9FC00 低端 RAM<br/>0x10000 boot_params · 0x20000 命令行"]
        B["0x9FC00 – 0x100000 保留（BIOS 洞）<br/>0xE0000 ACPI 表"]
        C["1 MB – 128 MB RAM<br/>16 MB 内核（解压区约 25 MB）<br/>64 MB bzImage 暂存（≤ 32 MB）<br/>96 MB initramfs（≤ 32 MB，到 RAM 末尾）"]
        D["128 MB – 3 GB 空（e820 不报）"]
        E["0xC000_0000 – 0xFEC0_0000 PCI MMIO 洞<br/>virtio-pci 的 BAR（DM-006/AMD）"]
        F["0xFEC0_0000 vIOAPIC · 0xFEE0_0000 vLAPIC<br/>（hypervisor 的设备）"]
    end
    A --> B --> C --> D --> E --> F
```

- RAM：`GUEST_RAM_BASE = 0`、`GUEST_RAM_MAX = 128 MB`，与 `vm_configs[2]` 的窗口相同。
- 低端的固定位置（boot_params、命令行、ACPI 表、内核）沿用 `x86_boot.h` 的 `X86_BOOT_*`：
  - 布局头文件不 include hypervisor 的头文件，只写同样的值；
  - host 测试逐项对照，与 ADR-0039 的做法相同。
- 暂存区是 VM2 自己的：
  - bzImage 在 64 MB，最多 32 MB；
  - initramfs 在 96 MB，最多 32 MB，正好到 RAM 末尾。
  - 今天的 bzImage 是 6 MB（协议 2.15，可重定位，KASLR 关），`init_size` 0x18F2000，所以内核的工作区是 [16 MB, 40.95 MB)，碰不到 64 MB 的暂存区。
  - `x86_boot_build` 运行期检查的是：工作区不压 initramfs、16 MB 处的拷贝目标不压暂存的源。它不检查工作区与暂存区是否重叠，也不需要：暂存区在 guest 运行前就读完了（gate ① F3 更正）。
- **PCI MMIO 洞** [0xC000_0000, 0xFEC0_0000)：
  - 4 GB 以下的常规位置，到 vIOAPIC 为止；
  - virtio-pci 的 BAR 由 DM-006/AMD 在里面分配，`\_SB.PCI0` 的 `_CRS` 由 DM-014/AMD 写出；
  - e820 不报这一段。Linux 自己从 e820 的空洞推出的 `pci_mem_start` 在 128 MB 附近，不是 3 GB，所以这个窗口只靠 `\_SB.PCI0` 的 `_CRS` 约束：DM-014/AMD 必须写出 [0xC000_0000, 0xFEC0_0000)（gate ① F6）。
  - DM 的 RAM 进不了这个洞（`mem_region_locked` 只接受 RAM 窗口）；在 DM-006/AMD 加上转发之前，访问 BAR 的 NPF 会停下 vCPU。
- 不放进布局的：
  - COM1（端口 0x3F8，IRQ 4）和 0xCF8/0xCFC 是端口，不是 GPA，由 DM-014/AMD 和 DM-012/AMD 定；
  - vCPU 数沿用 arm64 的 `GUEST_NR_VCPUS 2`。

### D2：e820 由这份布局经 `x86_boot_build` 生成，不另写

- DM-002/AMD 会复用 `x86_boot_build`（H-264 的票面）。它从 `ram_size` 写出 e820 的三段。
- 本票不新写 e820 生成器。host 测试用 VM2 的布局调用 `x86_boot_build`（一个假的 bzImage 放在 64 MB，initramfs 在 96 MB），检查：
  - e820 三段与布局一致，最后一段到 `GUEST_RAM_MAX` 为止；
  - 没有一段碰到 PCI 洞或 APIC 页。
- 这样 DM-002/AMD 拿到的是一份已经对着 VM2 布局跑过的生成器。

### D3：io_req 共享页在 Service VM 的 0xFE00_0000

- x86 `board.h` 新增 `BOARD_IO_REQ_IPA 0xFE000000`，取在 VM0 自己的空洞里：
  - 在 VM0 的 RAM（256 MB）之上；
  - 在 vIOAPIC（0xFEC0_0000）之下；
  - VM0 用 `pci=off` 启动，这一段没有别人用。
- 共 `NR_VMS` 页（今天是 3 页）。
- `svm.c` 的 `vm_arch_create` 对 VM0 照 arm64 `stage2.c` 的写法做：
  - 把每个 VM 的 io_req 页映射进 VM0 的 NPT：RW、NX，NPT 一侧是 WB。
    - guest 一侧实际是 UC-：svm.c 在 CPUID 里藏了 MTRR，Linux 于是认为 MTRR 类型是 UC，`memremap(MEMREMAP_WB)` 被降成 UC-，但仍然成功（gate ① F2）。
    - QEMU 上没有影响，acquire / release 协议也照样成立。真机上 guest 的 UC- 与 hypervisor 的 WB 是同一页的不同别名，轮询也慢。`svm.c` 带 `ponytail:`：上真机或要 io_req 性能时，给 guest 报 MTRRdefType=WB。
  - 设置 `io_req_base_ipa`；
  - 有一页没注册或映射失败，VM0 就创建失败，并打印是哪一页，与 arm64 相同。`io_req_pages_init` 在 `vm_init` 一开始就跑，所以“没注册”实际走不到。
  - 编译期检查：`BOARD_IO_REQ_IPA` 页对齐，在 VM0 的 RAM 之上，`NR_VMS` 页之后仍在 vIOAPIC 之下。host 测试只覆盖它编译的那一种配置。
- 不做 io_req 转发：VM2 的 PIO 归 DM-012/AMD，MMIO 归 DM-006/AMD。本票只让页有位置、能被 HSM 映射。

### D4：验证

- 新的 host 测试 `tests/host/x86_guest_layout_test.c`：
  - 布局各区不重叠、对齐：RAM 和内核 2 MB 对齐，暂存区 2 MB 对齐，PCI 洞 1 MB 对齐；
  - 与 hypervisor 对照：`X86_BOOT_*`、x86 `board.h` 的 `BOARD_LINUX_RAM_IPA` / `BOARD_DM_VM_RAM_SIZE`、vIOAPIC / vLAPIC 的地址；
  - io_req 页区：在 VM0 的 RAM（`BOARD_SERVICE_RAM_SIZE`）之上，在 vIOAPIC 之下，不碰 PCI 洞以外的 hypervisor 设备；
  - D2 的 e820 检查。
- `make test-x86-linux` 增加一步：VM0 跑 `/hsm_test 0`（arm64 gate 用的同一条默认路径）。期望输出：
  - `version 1.2`、`query self ok`、`query peer ok`；
  - `pause/resume ok`；
  - `negative ok`；
  - `io_req start`：HSM 经 `HC_IO_REQ_PAGE` 取到 VM1 的页（应为 0xFE00_1000）并映射成功。gate 只证明映射成功，不检查地址本身。
  - 然后 `/hsm_test 0 stop` 得到 `io_req handled 0`。
- 这条默认路径会暂停再恢复 VM1。这是 x86 上第一次对一个 SMP Linux VM 做 pause / resume（`lifecycle.S` 只有测试 guest，而且不 resume）。实现后的第一次运行就通过了，后面的 VM1 复位一步也照常。如果以后它失败，按时间盒规则记为 HV-045/AMD 的已知缺口，D3 改用一个只做 `IO_REQ_START` 的检查（gate ① F1）。
- “VM2 里 `/proc/iomem` 与布局一致”随出口 gate（HV-056）检查，票面已这样写。

## 不在本票

- 镜像装载、入口寄存器和 `vm_configs[2]` 在 x86 上的 `entry` / `bootinfo_ipa`（DM-002/AMD）。
- ACPI 表（DM-014/AMD）。
- DM 的 x86 构建：今天 `make dm` 只构建 arm64。头文件先只由 host 测试编译，DM-002/AMD 接进 DM。

## GoF 检查

不引入新结构。

- 布局是常量表，沿用 ADR-0039 的“两边各写一份，由测试对照”。
- io_req 页的映射照搬 arm64 `stage2.c` 的循环，没有抽出共用函数：两边的页表 API 不同（`s2_map` / `npt_map`），共用部分只有一个 `for`。
- 放弃的方案：
  - 让 DM include hypervisor 的 `x86_boot.h`：DM 和 hypervisor 的类型头文件（`types.h`）不同，耦合要到 DM-002/AMD 接 `x86_boot.c` 时一起解决。
  - 把 io_req 页放进 VM0 的 RAM 内（占一段 RAM）：要改 VM0 的 e820，还会让 Linux 把它当普通内存用。

## 时间盒

半天。到期未完成的部分记为已知缺口，转入 DM-002/AMD（H-264）。

## gate ① 评审（独立子代理，2026-12-02）

结论：**approve with changes**。0 个阻断、0 个主要、6 个次要（含措辞）、2 个 nit。实现已在工作树里时完成评审，评审者确认实现与 spec 一致。

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 次要 | `/hsm_test 0` 第一次在 x86 上 pause / resume SMP Linux VM1，没有先例 | 已实际跑过并通过；失败时的退路写进 D4 |
| 2 | 次要 | guest 里 `memremap(WB)` 实际是 UC-（CPUID 藏了 MTRR） | D3 写明；`svm.c` 加 `ponytail:` 和触发条件 |
| 3 | 次要 | “`x86_boot_build` 会检查工作区与暂存区”说多了 | 改为它实际检查的两项，并说明为什么不需要第三项 |
| 4 | 次要 | 决定要记进 ADR-0042；`vm_configs.c [2]` 和 board.h 的注释过时 | ADR-0042 加修订；两处注释已改 |
| 5 | 次要 | spec 缺改动清单 | 加“改动”表 |
| 6 | nit | “Linux 把空洞当作 PCI 地址”有误导 | 改为窗口只靠 `PCI0._CRS` 约束，DM-014/AMD 必须写出它 |
| 7 | nit | 加编译期检查 | `svm.c` 加 `_Static_assert` |
| 8 | nit | 映射失败只打印笼统的“no nested page table”；host 测试对照的是 board.h 宏而不是 `vm_configs[2]` | 失败时打印页号；后者接受（在 host 上编 x86 的 `vm_configs.c` 代价大） |

## gate ② 评审（独立子代理，2026-12-02）

结论：**approve**，风险 R3：hypervisor 的内存映射进了 guest 的 NPT，是隔离边界；真机上的缺口由 `svm.c` 的 `ponytail:` 记着。0 个阻断、0 个主要、2 个次要、4 个 nit：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 次要 | `vm_configs.c [2]` 的注释让人以为 x86 也有对照 `vm_configs[2]` 的测试；x86 的 `entry` 今天是 0 | 改写注释：x86 对照的是 board.h，`entry` 归 DM-002/AMD；host 测试加 `GUEST_BOOT_PARAMS == BOARD_LINUX_DTB_IPA` |
| 2 | 次要 | `GUEST_NR_VCPUS` 没有对照（变异存活） | 对照 `BOARD_DM_VM_VCPU_PCPU` 的元素个数 |
| 3 | nit | ADR-0042 修订引的是 ADR-0039 规则 1，对照规则是规则 4 | 改为“规则 1、4” |
| 4 | nit | 映射失败的 printk 在 `npt_lock` 里 | 记下页号，解锁后打印 |
| 5 | nit | 提交领域 | `svm.c` 按先例用 `[arch]`；`vm_configs.c` 的注释随测试提交（它点名的头文件和测试那时都已存在） |
| 6 | nit | gate 并不检查 0xFE00_1000 这个地址 | D4 改为“只证明映射成功” |
