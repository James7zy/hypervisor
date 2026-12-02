# DM-006/AMD：virtio-pci（modern）传输层

**状态**：独立评审完成（gate ① 与 gate ② 合并，见文末），修改已并入。
**Linear**：H-268（父票 DM-006）。**时间盒**：一天。超出部分记为已知缺口，交给 HV-056（H-269）或后续票。

## 目标

DM 的 virtio 后端（console、blk）在 x86 上以 virtio-pci 1.0（modern）设备的形式出现在 VM2 的 PCI 总线 0 上：
- 四个 vendor capability（common、notify、ISR、device cfg）指向一个 64 位内存 BAR，BAR 在 DM-004/AMD 的 PCI 洞（`0xC0000000`–`0xFEC00000`）里；
- 中断走 INTx，按 DM-005/AMD 的 `_PRT` 路由；
- virtqueue 和 feature 协商沿用 DM-006/通用 的核心，和 virtio-mmio 共用。

不做：legacy（0.9.5）接口、MSI-X、vhost。

验收（H-268）：
- host 测试覆盖 capability 链和 common cfg 的状态机；
- VM2 里 virtio-console、virtio-blk 能用。x86 Linux gate 检查以下几项：
  - hvc0 回显；
  - vda 读写；
  - GSI 17、18 上有中断。

## 改动

| 层 | 位置 | 内容 |
|---|---|---|
| hypervisor 通用 | `common/vm/vm_lifecycle.c` | 创建、复位、销毁 VM 时释放 DM 持有的全部 virq 线（`virq_release(…, VIRQ_SRC_DM)`），以免上一个 guest 留下的高电平在下一个 guest 里每次 EOI 都重新触发（评审发现 1） |
| x86 厂商中立 | `arch/x86/common/io_fwd.c/.h`（由 `pio_fwd.*` 改名） | 新增 `x86_io_forwards`（VM 是否有 DM）和 `x86_mmio_forward`：发布 `ACRN_IOREQ_TYPE_MMIO`。它和端口转发共用 `block_on`，由 `block_on` 记宽度、`io_wait`、`VCPU_EV_BLOCK_IO` 和 upcall，失败时整体撤回。MMIO 等待把 `pio_pend` 置 0，旧注释里的 `ponytail:` 随之解决 |
| x86 AMD 后端 | `arch/x86/svm/svm.c` | NPF：DM 拉起的 VM 访问不在总线上的 GPA 时进 `do_mmio`。`do_mmio`：vLAPIC 之外、本地总线不认领的地址交给 `x86_mmio_forward`；store 对寄存器的副作用在阻塞前写回（D6）。`vcpu_arch_io_complete` 不变：`x86_pio_take` 为 0 时走 `mmio_finish` |
| DM 通用 | `include/virtio.h` | 传输接缝 `struct virtio_where`、`virtio_attach`、`virtio_reset_all`（D1） |
| DM 通用 | `core/pci_core.c`、`include/pci_core.h` | `pci_emul_add_capability`：链从 0x40 起、按 dword 对齐、对 guest 只读。INTx：`pci_lintr_request` / `assert` / `deassert`，状态位 Interrupt Status，命令位 Interrupt Disable。`pci_intx_gsi` 由各架构提供（D3、D4） |
| DM 通用 | `hw/virtio_{console,block,net}.c` 及头文件 | 只改注册：去掉内嵌的 `virtio_mmio_dev`，`_init(ctx, ipa, irq, …)` 改为 `_init(ctx, &where, …)`，调用 `virtio_attach`。环处理不动 |
| DM 通用 | `core/main.c`、`core/launch.c` | `next_where`：arm64 照旧取最低空闲线并由它决定窗口；x86 取下一个 PCI slot（从 1 起）。x86 拒绝 `--vnet`、`--test-dev`、静态 VM 的 `--vcon`（D8）。`launch.c` 改调 `virtio_reset_all` |
| DM arm64 | `hw/virtio_mmio.c`、`include/virtio_mmio.h` | `virtio_attach`（从 32 个实例的池里取）；`virtio_mmio_reset_all` 改名为 `virtio_reset_all` |
| DM x86 | `hw/virtio_pci.c`、`include/virtio_pci.h`（新） | modern 传输层，详见“结构” |
| DM x86 | `arch/x86/pci_conf1.c`、`guest_layout.h` | `pci_intx_gsi` 的轮转写法与 `x86_boot_intx_gsi` 相同，常量放在 `GUEST_PCI_GSI` / `GUEST_PCI_GSIS`（D10） |
| 构建 | `Makefile` | 每个架构只链接一个传输层（D11）：`virtio_mmio.c`、`testdev.c` 只进 `dm`，`virtio_pci.c` 只进 `dm-x86`；新增 `virtio_pci_test` |
| 测试 | `tests/host/` | 新增 `virtio_pci_test`（148 项）；`pci_core_test` 新增 capability 和 INTx 测试（共 123 项）；`vm_lifecycle_test` 检查复位、销毁时释放 DM 线；`x86_io_fwd_test` 新增 MMIO 转发测试（27 项）；`pci_conf1_test` 检查 `pci_intx_gsi` 的轮转；`x86_guest_layout_test` 比对 `GUEST_PCI_GSI*`；三个后端测试改用新签名 |
| guest 内核 | `tests/x86/linux/x86-linux.config` | `VIRTIO_PCI`（不要 legacy）、`VIRTIO_CONSOLE`、`VIRTIO_BLK` |
| 门禁 | `tests/run_x86_linux_test.py` | DM 加 `--vcon --vblk /tmp/vda.img`。检查以下几项：<br>- 两个设备的 PCI 枚举行；<br>- `[vda] 64 512-byte logical blocks`；<br>- hvc0 回显；<br>- vda 读出 `HYPRDISK`，再写入第 1 扇区（VM0 退出后能读到 `WRITEOK`）；<br>- `/proc/interrupts` 中 `17-fasteoi virtio0`、`18-fasteoi virtio1` 的计数大于 0；<br>- DM 的 hvc0 / vda 计数行 |
| 镜像 | `tests/x86-linux-gate.sha256`、`tests/linux-gate.sha256` | x86 的内核和 initramfs 都重钉（内核配置与 DM 都变了）；arm64 的 initramfs 第 2 行重钉（DM 变了） |

## 结构

```mermaid
classDiagram
    class virtio_base {
        vops
        transport
        transport_dev
        queues
    }
    class virtio_transport {
        notify(base, vq)
    }
    class virtio_attach {
        <<one per arch>>
        virtio_attach(base, id, where)
        virtio_reset_all()
    }
    class virtio_mmio_dev {
        ipa, irq
        reg_read / reg_write
    }
    class virtio_pci_dev {
        pi : pci_vdev
        common / ISR / device / notify
    }
    class pci_vdev {
        cfgdata, bar[]
        prevcap, capend
        lintr
    }
    class backend {
        console / blk / net
        virtio_ops
    }
    backend --> virtio_attach : _init(ctx, where)
    virtio_attach <|.. virtio_mmio_dev : arm64 (dm)
    virtio_attach <|.. virtio_pci_dev : x86 (dm-x86)
    virtio_mmio_dev ..|> virtio_transport
    virtio_pci_dev ..|> virtio_transport
    virtio_pci_dev --> pci_vdev : vdev_init, barread/barwrite
    backend *-- virtio_base
```

BAR 4（64 位，16 KB）的布局与 ACRN `virtio_set_modern_bar` 相同，每个结构占一页：

| 偏移 | 结构 | capability `cfg_type` | 访问 |
|---|---|---|---|
| `0x0000` | common cfg | 1 | 每个字段按自身宽度访问；环地址可用两个 dword 或一次 8 字节（PCI core 拆成两次） |
| `0x1000` | ISR | 3 | 读出即清零，并拉低 INTx |
| `0x2000` | device cfg | 4（`cfgsize` 为 0 时不加） | 按后端的 `cfgsize` 限界 |
| `0x3000` | notify | 2，`notify_off_multiplier` 4 | queue n 的门铃在 `4n`，写入的值不看 |

```mermaid
sequenceDiagram
    participant G as VM2 virtio 驱动
    participant H as hypervisor（svm.c / io_fwd.c）
    participant D as hyper-dm（pci_core / virtio_pci）
    participant B as 后端（console / blk）
    G->>H: 写 notify（BAR4+0x3000），NPF
    H->>D: x86_mmio_forward → io_req（MMIO，写）+ upcall
    D->>B: bar_write → qnotify
    B->>D: vq_relchain，vq_interrupt：isr |= 1
    D->>H: pci_lintr_assert → SET_IRQLINE HIGH（GSI 17）
    D->>H: io_req 完成
    H->>G: vIOAPIC 电平中断（fasteoi）
    G->>H: 读 ISR，NPF
    H->>D: io_req（MMIO，读 1 字节）
    D->>H: 值 1；isr 清零，SET_IRQLINE LOW
    H->>G: 结果写回寄存器，RIP 前移；EOI 时电平已经拉低，不再触发
```

## 决定

- **D1 传输接缝。** 采用 Bridge 模式：后端只认 `virtio_attach(base, id, where)`，链接哪个传输层由架构决定。`struct virtio_where` 两边各取所需：
  - virtio-mmio 用 `ipa` 和 `irq`；
  - virtio-pci 用 `slot`，中断线由 slot 推出。
  
  放弃的做法：
  - 在每个后端里用 `#ifdef` 选传输层，三个后端都要重复；
  - 在 `virtio_ops` 里加传输回调，那样后端要管它不该管的东西；
  - ACRN 的做法是 `virtio_base` 直接绑定 PCI，我们的 arm64 不用 PCI，不适用。
  
  H-268 写的是“后端代码不动”。实际上环处理和设备逻辑没有改，每个后端只改了注册那一行和 init 签名。要让同一份后端挂在两种传输上，这是最小的改法。
- **D2 一个 BAR、四页。** 与 ACRN 的 modern 布局相同。BAR 是 64 位的，但 PCI 洞在 4 GB 以下，所以高半总是 0。不提供 legacy I/O BAR（ADR-0011；PCI0 也没有 I/O 窗口）。
- **D3 INTx 是电平。** 设备一有已用缓冲（`vq_interrupt`）就拉高线，`Interrupt Status` 置位；guest 读 ISR 时清掉原因并拉低线（virtio 1.x 4.1.4.5）。重复 assert 不会重复发 hypercall：`lintr.driven` 记着线当前是高还是低。命令寄存器的 Interrupt Disable 只压住线，不清状态位；清掉这一位时，设备如果仍在 assert，线会重新拉高。复位（status 写 0、`virtio_reset_all`）也会拉低线。拉线的 hypercall 被拒（例如复位期间 vCPU 全停）时，DM 不把这次当成已生效，下次变化再发一遍；hypervisor 在 VM 创建、复位、销毁时释放 DM 的线（评审发现 1）。
- **D4 中断线由 slot 决定，不进 DM 的 irq 表。** x86 的 `guest_check` 要求 `ctx->irqs` 为空，因为 PCI 线按 slot 由固件路由，而且可以共享。`pci_lintr_request` 在已有设备里查找同一条线，查到就返回 `-EBUSY`。不支持共享，所以 slot 1–4 可以用，slot 5 会和 slot 1 撞线。见 `ponytail:` 注释与“已知缺口”。
- **D5 capability 链整体只读。** guest 写 0x34、链头或链体都会被忽略；链尾之后的 device-specific 区照常可写。MSI / MSI-X 需要可写的控制字，等它们来的时候再单独挖出来（`ponytail:` 注释）。因此不提供 `VIRTIO_PCI_CAP_PCI_CFG`（virtio 1.x 4.1.4.9 要求有，ACRN 有）：它的窗口字段必须让 guest 可写。Linux 不用它；遇到第一个要用它的驱动（例如固件加载器）时再加（`ponytail:` 注释）。
- **D6 MMIO 转发的顺序。** `do_mmio` 在转发之前，先把 store 对寄存器的副作用（STOS 改 RDI、RCX）写回。这样即使转发失败、vCPU 被停住，寄存器也是一致的。RIP 前移和 load 的结果等应答到了才写（`vcpu_arch_io_complete` → `mmio_finish`），这与 arm64 `mmio_forward` 的分工相同。转发范围是 DM 拉起的 VM（`VM_LOAD_POST_LAUNCHED`）的全部未映射 GPA，与 ACRN 相同。端口只转发 CF8–CFF 是 D9（DM-012/AMD）的规定，这里不变。
- **D7 common cfg 的规则。**
  - `queue_enable` 只接受 1，modern 驱动关队列要靠设备复位；
  - `queue_size` 只接受不超过后端上限的 2 的幂（split ring）；
  - 队列开着时，大小和环地址都不能改；
  - `msix_config` 和 `queue_msix_vector` 读出 `VIRTIO_MSI_NO_VECTOR`，写入忽略。Linux 找不到 MSI-X capability，会退回 INTx。
- **D8 x86 只开放 console 和 blk。** 下面几项直接拒绝，并说明原因：
  - virtio-net：guest 配置里 `CONFIG_NET=n`，门禁也没有 tap；
  - `--test-dev`：它是 arm64 VM1 地址上的 virtio-mmio 设备；
  - 静态 VM 的 `--vcon`：静态 VM 的表里没有 PCI。
- **D9 改名 `pio_fwd` → `io_fwd`。** 端口和 MMIO 的转发共用同一套阻塞与撤回逻辑，放在 `arch/x86/common`，遵守 ADR-0032 的临时规则：厂商中立的代码不进 `svm.c`。
- **D10 GSI 常量放在 DM 的布局头里。** `pci_conf1.c` 要用 `pci_core.h`，后者引入了 `<stdbool.h>`；这与 hypervisor 的 `<types.h>`（`typedef _Bool bool`）不能出现在同一个编译单元里。所以按 DM-004/AMD 的惯例，在 `guest_layout.h` 里镜像这两个常量，由 `x86_guest_layout_test` 比对。
- **D11 每个架构链接一个传输层。** `virtio_attach` 在两个传输层里同名。arm64 链接 virtio-mmio 和 testdev，x86 链接 virtio-pci。host 测试按需选择链接哪一个。

## Intel 侧（ADR-0032 的评审问题）

| 步骤 | AMD（本切片） | Intel（VMX，以后移植） |
|---|---|---|
| 捕获 | NPF，`EXITINFO2` 是 GPA，`EXITINFO1` 是错误码 | EPT violation，VMCS `GUEST_PHYSICAL_ADDRESS` 和 exit qualification |
| 进入 MMIO 路径的条件 | 最终翻译未命中，并且（vLAPIC、本地总线或 `x86_io_forwards`） | 相同条件，换成 qualification 的位 |
| 取指和解码 | `guest_fetch` 和 `instr_emul`（`arch/x86/common`） | 相同 |
| 转发 | `x86_mmio_forward(v, &acc)` | 相同 |
| store 的寄存器副作用 | `gpr_out`（VMCB 的 RAX，帧里的其他寄存器） | 帧里的 GPR（VMCS 没有 RAX） |
| 完成 | `vcpu_arch_io_complete` → `mmio_finish` | 相同，只换 RIP 和 RAX 的位置 |

DM 侧（PCI core、virtio-pci、INTx）不分厂商，Intel 直接共用。

## 模式对照（GoF）

| 模式 | 用在哪里 |
|---|---|
| Bridge | 后端（抽象）与传输层（实现）通过 `virtio_attach` 和 `struct virtio_transport` 分开（D1） |
| Template Method | PCI core 的 `emulate_pci_cfgrw` 和 BAR 分派是固定骨架，`pci_vdev_ops` 的回调是可变部分，沿用 DM-012/通用 |
| Strategy | `pci_intx_gsi`：路由规则由各架构提供 |
| 没有用的模式 | 没有加 Factory 或注册表：每个架构只链接一个传输层，链接器就够了 |

## 已知缺口

- INTx 不能共享：第 5 个用 INTx 的设备会和第 1 个撞线。触发条件是 DM 需要超过 4 个 PCI 设备（ACRN 的 pirq 计数）。
- 没有 MSI-X：所有队列共用一条电平线。触发条件是做 virtio-net 多队列或性能工作时另开票。
- x86 上没有 virtio-net，也没有静态 VM 的 virtio。
- BAR 空间只分配不回收（沿用 DM-012/通用 的 `ponytail:`），设备不能移除。
- 没有 `VIRTIO_PCI_CAP_PCI_CFG`（D5）。
- guest 复位时只复位 virtio 状态，PCI 配置空间（命令寄存器、BAR 位置）保持不变。ACRN 的 `vm_reset_vdevs` 会把 PCI 设备 deinit 再 init。Linux 开机会重新使能设备、清掉 INTxDIS，所以风险低。触发条件：第一个依赖开机时配置空间为初值的 guest。
- 转发出去的 load 不先试算一遍；当前解码器接受的 load 都能完成仿真（`svm.c` 的 `ponytail:`）。

## 验证

- host：`make host-test` 全部通过，其中 `virtio_pci` 148 项、`pci_core` 123 项、`x86_io_fwd` 27 项、`vm_lifecycle` 356 项。
- 构建：`make dm`、`make dm-x86`、`make test-x86-stub`。
- 门禁（全部通过）：
  - x86 Linux 连续 3 次 PASS：每次都完成 hvc0 回显、vda 读写，GSI 17/18 上有中断；DM 退出行为 `io_req 1393 unhandled 0 hsm 1393`；
  - `make test`；
  - `make test-linux`（arm64 initramfs 只换了 DM）；
  - `test-x86` 7/7、boundary、stub。

## 评审

独立评审由后台 subagent 完成，风险级别 R2：改了 NPF 路径，把 guest → DM 的信任边界扩到 DM 拉起的 VM 的全部未映射 GPA。

| # | 级别 | 发现 | 处理 |
|---|---|---|---|
| 1 | 重要 | INTx 电平线拉高后，如果 guest 复位或 DM 退出，hypervisor 里的线会一直是高：拉低的 hypercall 因为 vCPU 全停而被拒，DM 却已把 `driven` 记成低。下一个 guest 每次 EOI 都会再次触发，形成中断风暴 | hypervisor 在 `vm_create` / `vm_reset` / `vm_destroy` 释放 DM 的线；DM 只在 hypercall 成功时更新 `driven`。分别由 `vm_lifecycle_test` 和 `pci_core_test` 覆盖 |
| 2 | 小 | common cfg 的分派键 `size << 8 \| o` 在偏移 ≥ 0x100 时会撞到别的字段（0x114 被当成 STATUS，写 0 会复位设备） | 结构之外的偏移直接返回；`virtio_pci_test` 覆盖 |
| 3 | 小 | 没有 `VIRTIO_PCI_CAP_PCI_CFG`，也没有记下 | 记为 D5 的一部分，加 `ponytail:` 注释，列入已知缺口 |
| 4 | 小 | 已知缺口不全 | 补上 PCI_CFG、复位时的 PCI 配置空间、load 试算三项 |
| 5 | 细节 | `_PRT` 的轮转公式有了第二份，文档仍写“只有一份” | `x86_guest_layout_test` 对每个 slot、每个 pin 比对两份公式；文档已改 |
| 6 | 细节 | 转发的 load 没有试算，完成时忽略 `mmio_finish` 的失败 | 加 `ponytail:` 注释（当前解码器接受的 load 都能完成仿真） |
| 7 | 细节 | arm64 静态 VM 路径中 testdev 和 console 的注册顺序反了 | 恢复原来的顺序 |
| 8 | 小 | 测试缺口 | 补上：越界的 common 偏移、注册失败后 BAR 已从 MMIO 表撤下、拉线被拒后恢复。`cfgsize` 为 0 时只有三个 capability 的情况未补（代码只是一行条件） |
| 9 | 细节 | arm64 架构文档没提传输接缝；D1 偏离了“后端代码不动” | 文档补一句；偏离在 D1 写明，并在 Linear 上说明 |

评审确认没有问题的部分：
- `block_on` 的发布、阻塞和撤回；
- 静态 VM 不受影响；
- NPF 条件保留了原有的保护；
- 完成路径；
- capability 链与写保护；
- INTx 的电平语义和 Interrupt Disable；
- common cfg 的宽度、偏移与 Linux 的访问方式一致；
- ISR 读清；
- notify；
- device cfg 限界；
- 两条复位路径；
- arm64 的 `next_where` 与原来相同；
- 每个架构只链接一个传输层；
- gate 和内核配置。

第一轮门禁中有两处 gate 脚本问题，都不是设备的问题：
- 获得焦点的 VM 自己的 printk（不带 `[vmN]` 前缀）混进了 hvc0 回显的输出；
- `WRITEOK` 后面没有换行，结束标记因此不在行首。

修法：
- VM2 的 shell 检查开始前执行 `dmesg -n 1`，不再让内核往它的控制台打印，日志缓冲照常保留。按行过滤不够：printk 也会插在一行中间（`HYPRDISK[ 7.21] …`），而且会误删 `check_vm` 要读的 dmesg 行；
- 命令末尾补 `echo`。
