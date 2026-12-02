# HSM-007/AMD：HSM 模块在 x86 Service VM 里工作，upcall 是 vIOAPIC 上的一条 GSI

> **归属**：[H-262](https://linear.app/jamestam/issue/H-262)（父票 HSM-007，H-148），批次 AMD-DM。**状态**：设计已过 gate ①（approve with changes，已并入，见文末）。
> **前提**：ADR-0034（调用号与 x86 参数寄存器）、ADR-0042（x86 guest 的精简 ACPI）、XL-020（x86 Service VM，模块支持已打开）。

## 现状

- `guest/hsm/hsm.c` 只能在 arm64 上编译：
  - hypercall 走 `arm_smccc_1_1_hvc`，调用号是 SMCCC vendor 号 `0x87000000 | nr`；
  - upcall 线和对端 RAM 窗口从设备树的 `hyper,hsm` 节点取（`irq_of_parse_and_map`、`hyper,peer-ram`）。
- hypervisor 这边已经是架构无关的：
  - `vm_service_upcall` 在 Service VM 的 `upcall_irq` 上发一个边沿（`virq_pulse`，`VIRQ_SRC_HV`）；
  - 调用方有两个：`vm_lifeline_post`（VM 关机或复位）和 arm64 的 io_req 转发。
- x86 的现状：
  - `BOARD_HSM_UPCALL_IRQ` 是 0，即没有 upcall；
  - DSDT 里只有 COM1；
  - `do_vmmcall` 把 RAX 直接当调用号，不带 vendor 前缀（ADR-0034 §1）；
  - x86 没有 io_req 转发：`svm.c` 的 PIO 和 NPF 两处 `ponytail:` 都写着“AMD-DM 再做”。

## 决定

### D1：只在 hypercall 封装这一层分架构

- `hsm_hc.h` 的 `HV_HSM_HC(nr)` 改为不分架构的调用号 `nr`。头文件的注释本来就说线上编码归各架构（“see hsm.c”），只是值里还带着 arm64 的前缀。
  - arm64 的封装自己加 `0x87000000`（`HSM_HVC(id)`），线上值不变；
  - x86 把 `nr` 直接放进 RAX。`do_vmmcall` 取 `(u32)RAX` 当调用号，带前缀会得到 `HC_ENOSYS`。
  - 与 ADR-0034 §1 一致：通用层只认调用号，陷入编码按架构定。
- `hsm.c` 现有的 `hsm_hvc` / `hsm_hvc2` / `hsm_hvc5`：
  - arm64 保留，仍走 `arm_smccc_1_1_hvc`；
  - x86 以 `hsm_hvc5` 为底，`hsm_hvc` / `hsm_hvc2` 调它，参数补 0。带 `shortcut:`：只有 AMD 的 VMMCALL，Intel 后端要换成 VMCALL。寄存器按 ADR-0034：RAX 调用号进、状态出；a1..a5 是 RDI、RSI、RDX、R10、R8；RDI 带回值。
- ioctl、io_req 消费者、事件和内存这些逻辑一行不动。

### D2：upcall 是 vIOAPIC 的 GSI 23，由 DSDT 里的 HSM 设备描述

- x86 `board.h`：`BOARD_HSM_UPCALL_IRQ 23U`。
- GSI 的选择：
  - `_CRS` 用扩展 `Interrupt()` 描述符。Linux 6.12 对它不做 override 检查（`acpi_dev_resource_interrupt` 里 `check_override=false`），在任何 GSI 上都按写的边沿、高有效生效，与 `virq_pulse` 的边沿语义一致。COM1 要加 ISO，是因为它用的是 `IRQNoFlags()`（gate ① F2 更正）。
  - 取最后一个引脚 23，只是为了避开 ISA 的 0–15 和以后 PCI INTx 常用的 16–19。vIOAPIC 有 24 个引脚，`vm_arch_virq_route` 接受 23。
  - `HYPR0001` 不是注册过的 ACPI 厂商 ID，格式合法，只在本 hypervisor 里用。
- `x86_boot_cfg` 增加 `upcall_gsi` 字段，0 表示没有 HSM 设备：
  - 非 0 时，DSDT 在 COM1 之后再接一段 `Scope (\_SB) { Device (HSM0) }`；
  - `_HID "HYPR0001"`，`_CRS` 写一个扩展 `Interrupt (Consumer, Edge, ActiveHigh, Exclusive) {gsi}`；
  - AML 由 iasl 生成，GSI 这 4 个字节在构建时填入。
  - `svm.c` 把 VM 配置的 `upcall_irq` 传进来，所以只有 Service VM 的 DSDT 里有这个设备。这比 arm64 更严：arm64 两个 VM 共用一个 DTB，VM1 也看得见 `hyper,hsm`。
- 模块侧不按架构分，按固件描述分，与常见驱动“先 OF 后 ACPI”相同：
  - 先找设备树的 `hyper,hsm` 节点，即今天的路径。x86 内核没有 `CONFIG_OF`，这一步什么也找不到。
  - 没有节点时走新增的 `hsm_acpi_irq()`（只在 `CONFIG_ACPI` 下编译）：`acpi_dev_get_first_match_dev("HYPR0001")` 找到 ACPI 设备，`acpi_get_first_physical_node` 取 ACPI 为它创建的 platform 设备，再取 `platform_get_irq_optional(…, 0)`。arm64 的 gate 内核没有开 ACPI。
  - 找不到时行为与 arm64 相同：打一行警告，io_req 消费者和事件 fd 关闭（`-ENODEV`）。

### D3：对端 RAM 窗口不在 x86 上做

- 票面要求 `_CRS` 里也给出对端 RAM 窗口（对应 `hyper,peer-ram`）。不做，理由：
  - 那个窗口是 XL-017（ADR-0036）为**静态** VM1 的 virtqueue 准备的；
  - AMD-DM 的出口（HV-056）是 DM 拉起的 VM2，它的 RAM 按 ADR-0038 来自 Service VM 自己的页（`HC_VM_MEM_REGION`），用不到窗口；
  - x86 的 NPT 也没有这条映射。
- x86 上 `peer_ram.size` 保持 0，`mmap` 返回 `-ENODEV`，与没有窗口的 arm64 profile 相同。
- 以后要给静态 VM1 做 virtio 时再加，作为已知缺口记在 H-262。

### D4：验收用 lifeline 事件证明中断驱动；io_req 端到端随 x86 转发一起做

- 验收的变化：
  - 票面写的是“io_req 由 upcall 中断送达”，但 x86 上还没有产生 io_req 的路径。PIO 转发是 DM-012/AMD（H-267）的第一项，MMIO 转发随 virtio-pci（H-268）。
  - 同一条 upcall 线还有另一个调用方 `vm_lifeline_post`，所以本票用它验证。
  - HSM 的 ISR 不区分原因，io_req 和事件走同一个 `hsm_upcall_isr`。
- gate 的步骤（`make test-x86-linux`）：
  1. VM0 `insmod /lib/hsm.ko`。加载成功本身就说明 `HC_VERSION` 的 major 匹配，否则 `hsm_init` 返回 `-EPROTONOSUPPORT` 或 `-ENODEV`。
  2. VM0 跑 `/hsm_test 0 evfd`，期望输出与 arm64 相同：`HSM: vm0 evfd range -22 none -22 set 0 again -16 other -1 drop 0`。`set 0` 说明模块找到了 upcall 线（没有线时得到 `-19`），并且 `HC_VM_QUERY` 在 x86 上经封装走通了。
  3. 记下 VM0 `/proc/interrupts` 里 `hsm-upcall` 的计数（两个 CPU 列相加），并断言这一行是 `IO-APIC 23-edge`，即在 guest 里核对触发方式。VM1 `reboot -f`，等到 `[hv] SVM: VM1 reset` 之后再读，计数要增加（≥1）。IRR 在 `vm_guest_stop` 里同步置位，早于控制台往返。这就是 `vm_lifeline_post → vm_service_upcall → vIOAPIC GSI 23 → hsm_upcall_isr`。
- io_req 经 upcall 的端到端（DM 消费者、`IO_REQ_DONE`）在 DM-012/AMD 验收：写进 H-267 描述的验收项，不只是评论（gate ① F1）。
- “`HC_VERSION` 匹配”按 ADR-0035 的含义理解为 major 匹配：模块对 major 不符拒绝加载，minor 取两者较小的那个。gate 不把版本字写死（gate ① F6 不采纳），写死会让每次 minor 升级都打断 gate；两个 VM 的版本字相同已由 XL-020 的检查覆盖。

### D5：构建与镜像

- `build.sh` 把 `guest/hsm` 的四个源文件（`hsm.c`、`hsm_hc.h`、`hsm_uapi.h`、`Makefile`）复制到 `$OUT/hsm`，用 `M=` 构建，不在源目录里留产物。`hsm.ko` 放进 initramfs 的 `/lib/hsm.ko`。`make hsm` 仍只构建 arm64。
- x86 的 `/init` 加 `mount -t devtmpfs devtmpfs /dev`：从 initramfs 启动时内核不挂 devtmpfs，没有它就没有 `/dev/acrn_hsm`。arm64 的 init 本来就挂。
- `hsm_test.c` 用宿主 gcc 静态编译为 x86 程序，放在 `/hsm_test`。这就是票面“host 测试在 x86 构建下也通过”的落点：`hsm_test.c` 是 guest 里跑的用户态冒烟程序，不是 `tests/host`。
- 两个镜像重新钉 sha256。
- `hcver.ko` 保留，它的 `shortcut:` 注记改写：
  - VM0 那一半（`HC_VERSION`）现在由 `hsm.ko` 覆盖；
  - VM1 那一半（`HC_EPERM`）没有别的见证。
  - 删除条件改为“有别的 gate 在非 Service VM 里检查 EPERM”。

```mermaid
sequenceDiagram
    participant V1 as VM1 Linux
    participant SVM as svm.c（0xCF9）
    participant LC as vm_lifecycle.c
    participant VQ as virq / vIOAPIC（VM0）
    participant H as VM0 hsm.ko
    V1->>SVM: outb(6, 0xCF9)
    SVM->>LC: vm_guest_stop → vm_lifeline_post(RESET)
    LC->>VQ: vm_service_upcall → virq_pulse(GSI 23, VIRQ_SRC_HV)
    VQ->>H: RTE 23 → vLAPIC 向量 → hsm_upcall_isr
    H->>H: 唤醒消费者；有事件 fd 时 schedule_work
```

```mermaid
classDiagram
    class hsm_c {
        hsm_hvc() / hsm_hvc2() / hsm_hvc5()
        hsm_init：OF，否则 hsm_acpi_irq()
        ioctl、io_req、事件、内存（不分架构）
    }
    class arm64_hvc {
        arm_smccc_1_1_hvc(0x87000000 | nr)
    }
    class x86_vmmcall {
        VMMCALL：RAX/RDI/RSI/RDX/R10/R8
    }
    class of_lookup {
        hyper,hsm 节点（arm64 DTB）
    }
    class acpi_lookup {
        HYPR0001 → platform IRQ（x86 DSDT）
    }
    hsm_c --> arm64_hvc : CONFIG_ARM64
    hsm_c --> x86_vmmcall : CONFIG_X86
    hsm_c --> of_lookup : 先
    hsm_c --> acpi_lookup : 没有 OF 节点时
```

## 不在本票

- x86 的 io_req 转发（PIO：H-267；MMIO：H-268）及 io_req 经 upcall 的端到端验收。
- 对端 RAM 窗口（D3）。
- 关闭 `hsm_init` 在没有 hypervisor 时发 hypercall 的问题：arm64 有同样的 `ponytail:`，x86 上同样记一笔。不在 hypervisor 下加载，VMMCALL 会 #UD。
- DM 的 x86 部分。

## GoF 检查

- D1 是**适配器**：同一组函数签名（`hsm_hvc*`），按架构编译不同实现。用 `#ifdef CONFIG_ARM64 / CONFIG_X86` 选择，没有函数指针表，因为一个内核只有一种架构，运行时不需要切换。
- D2 的模块侧不是按架构的适配器，而是固件描述的两条查找路径（OF、ACPI），沿用内核驱动的惯例。
- 放弃的方案：
  - 做一个“平台操作表”（`struct hsm_arch_ops`）：多一层间接，没有运行时多态的需要。
  - ACRN 的专用中断向量（`HYPERVISOR_CALLBACK_VECTOR`）。上游 6.12 已有 `arch/x86/kernel/cpu/acrn.c`，不用改内核源码，但代价是：
    - 要开 `CONFIG_ACRN_GUEST`；
    - hypervisor 要在 CPUID 0x40000000 冒充 ACRN，这会连带改变 guest 的其他行为（TSC、x2APIC 相关的叶）；
    - 向量直接注入 vLAPIC，绕开通用 virq（ADR-0033）；
    - 模块的 upcall 代码要与 arm64 分开。
    （gate ① F3 更正了原先“要改 guest 内核”的理由。）
  - 只用 `module_platform_driver` 的 ACPI match 表：要把 `hsm_init` 拆成 probe，等于重写初始化顺序；`acpi_dev_get_first_match_dev` 在现有顺序里就能取到 IRQ。

## 验证

- `make test-x86-linux` 连跑 3 次绿，含 D4 的三步。
- `make host-test`：`x86_boot` 的 host 测试新增两项：
  - `upcall_gsi = 23` 时 DSDT 带 HSM 设备、GSI 字节为 23、校验和正确；
  - `upcall_gsi = 0` 时 DSDT 与今天逐字节相同。
- arm64 回归：`make test`、`make test-linux` ×3。
  - arm64 gate 的 `hsm.ko` 在钉住的 initramfs 里，不是每次从源码构建。
  - 所以要按新源码对 `../linux-6.12.103` 重建 `hsm.ko`，替换 initramfs 里的那一份，重新打包，更新 `tests/linux-gate.sha256` 第 2 行。这样 `make test-linux` 跑的就是改过的 arm64 路径，HSM 的全部步骤都要不变。
  - 配方写进 `docs/devlog/2026-11-06-linux-gate-rebuild.md` 的修订。
- `make test-x86`、`check-arch-boundary`、`test-x86-stub`。

## 时间盒

一天。到期未完成的部分记为已知缺口，转入 DM-012/AMD（H-267），io_req 端到端也在那里。

## gate ① 评审（独立子代理，2026-12-02）

结论：**approve with changes**。0 个阻断、1 个主要、5 个次要、6 个 nit：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| F1 | 主要 | D4 换掉了一条验收，必须写到有约束力的地方 | 关票评论写明 D3 / D4；H-267 的描述里加验收项“io_req 由 upcall 中断送达” |
| F2 | 次要 | “GSI ≥ 16 才不被改写触发方式”的理由不对：扩展 `Interrupt()` 不做 override 检查 | spec、ADR-0042 修订和 `x86_boot.c` 的注释都改了措辞；GSI 23 不变 |
| F3 | 次要 | 否决 ACRN 回调向量的理由不对：上游已有 `acrn.c` | 保留否决，改写理由 |
| F4 | 次要 | D5 漏了 `/dev`：initramfs 启动不挂 devtmpfs | D5 写明；`build.sh` 的 `/init` 已挂 |
| F5 | 次要 | gate 第 3 步可以更强 | 断言 `IO-APIC 23-edge`、两列相加、等到复位行之后再读、增量 ≥ 1 |
| F6 | 次要 | “版本匹配”只证明了 major | 不采纳写死版本字，理由见 D4 |
| N1 | nit | `build.sh` 用通配复制，会带进陈旧的 `hsm.mod.c` | 改为四个文件的显式清单 |
| N2 | nit | D1 写的是 `hsm_vmmcall`，代码以 `hsm_hvc5` 为底 | 改文字 |
| N3 | nit | `HYPR` 未注册 | spec 与 ADR-0042 修订写明 |
| N4 | nit | VMMCALL 写死 | `hsm.c` 加 `shortcut:` |
| N5 | nit | 时间盒的去向与推迟的工作不在同一张票 | 统一为 H-267 |
| N6 | nit | `make hsm` 只有 arm64 | D5 写明 |

## gate ② 评审（独立子代理，2026-12-02）

结论：**approve**，风险 R1。0 个阻断、0 个主要、2 个次要、7 个 nit。评审者把生成的 DSDT 用 `iasl -d` 反汇编核对过，并比对了改动前后 arm64 `hsm.o` 的反汇编：线上调用号不变。

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 次要 | host 测试用模板里本来就有的 23，GSI 偏移写错也测不出；拒绝路径只看了一个字节 | 改用 GSI 5，逐字节比对整个设备；拒绝改用 `reject()`，核对什么都没写。把偏移改成 30 验证过，测试会失败 |
| 2 | 次要 | `architecture-x86.md` 还写“DSDT 里只有 COM1” | 补“Service VM 另有 HSM0” |
| 3 | nit | ACPI 路径下警告仍写“no hyper,hsm upcall line” | 不改：这串字编进了两份钉住的 `hsm.ko`，改了要为一行日志重钉两个镜像。下次 `hsm.c` 有功能改动时顺手改 |
| 4 | nit | devlog 配方用了 `{a,b}`，还在仓库根目录建目录 | 改为 `mktemp -d` 和显式文件清单 |
| 5 | nit | `X86_BOOT_GSI_MAX` 与 `VIOAPIC_PINS` 重复 | `svm.c` 加 `_Static_assert` |
| 6 | nit | `CONFIG_X86` 也匹配 i386，那里没有 r8 / r10 | 改为 `CONFIG_X86_64`，32 位构建会落到 `#error` |
| 7 | nit | `hsm_hc.h` 一行过长 | 重排 |
| 8 | nit | `upcall_line()` 没有 self-test | 拆出 `upcall_count()`，self-test 覆盖一行正例和两个反例 |
| 9 | nit | ADR-0042 流程图还写“x86 今天没有 HSM” | 改标签 |

改完后两份 `hsm.ko` 重新构建，与钉住镜像里的 md5 相同，所以 gate 的证据仍然有效。
