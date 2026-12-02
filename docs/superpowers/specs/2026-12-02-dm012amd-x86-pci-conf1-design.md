# DM-012/AMD：x86 端口 I/O 转发与 CF8/CFC 配置机制

**状态**：独立评审完成（gate ① 与 gate ② 合并，见文末），修改已并入。
**Linear**：H-267（父票 DM-012）。**时间盒**：一天。超出部分记为已知缺口，交给 DM-006/AMD（H-268）、HV-056（H-269）。

## 目标

DM 拉起的 x86 VM（VM2）能通过 PCI 配置机制 #1（端口 CF8 / CFC-CFF）看到 DM 的 PCI 总线 0，并在上面找到 DM-012/通用 的 hostbridge。为此要补上一条通路：hypervisor 不认领的端口访问，要像 arm64 的 MMIO 那样，作为 io_req 转发给 DM。

验收（H-267）：
- host 测试覆盖 CF8 解码，以及数据端口的 1 / 2 / 4 字节访问；
- VM2 的内核日志出现 `PCI: Using configuration type 1` 和 `[1275:1275] ... class 0x060000`；
- 每次转发都会让 VM0 的 `hsm-upcall`（GSI 23）计数增长；
- `lspci` 放到出口门禁 HV-056（H-269）里检查。

## 改动

| 层 | 位置 | 内容 |
|---|---|---|
| hypervisor 通用 | `include/io_req.h`、`common/io/io_req.c` | `struct acrn_pio_request`（ACRN 同名，字段与 MMIO 请求同偏移）；`io_req_publish_pio` 发布 `ACRN_IOREQ_TYPE_PORTIO`，与 `io_req_publish` 共用取空槽与发布两段 |
| hypervisor 通用 | `common/hypercall/hypercall.c` | `HC_VERSION_MINOR` 2 → 3 |
| x86 厂商中立 | `arch/x86/common/pio_fwd.c/.h`（新） | `x86_pio_forward`：只转发 `VM_LOAD_POST_LAUNCHED` 的 VM 的 CF8–CFF（D9）；发布、记下宽度、`io_wait`、`VCPU_EV_BLOCK_IO`、`vm_service_upcall`，失败时全部撤回。`x86_pio_take`：取回并清掉等待中的宽度。`x86_pio_in_rax`：IN 结果并入 RAX |
| x86 AMD 后端 | `arch/x86/svm/svm.c` | `do_ioio`：总线不认领时先试 `x86_pio_forward`，成功就把 RIP 移到 EXITINFO2 并返回；`vcpu_arch_io_complete`：`x86_pio_take` 非 0 时按宽度写 VMCB 的 RAX，否则走原来的 `mmio_finish` |
| HSM | `guest/hsm/hsm_uapi.h`、`hsm_hc.h`、`hsm.c` | ABI 1.3：`hv_hsm_io_req` 尾部追加 `type` 和 `reserved`（32 → 40 字节），`HV_HSM_IO_TYPE_PORTIO` / `MMIO`；旧的 32 字节 WAIT / COMPLETE（`_V10`）照常服务，按 `_IOC_SIZE(cmd)` 拷贝 |
| DM 通用 | `devicemodel/include/inout.h`、`core/inout.c`（新） | 端口表：ACRN `inout.h` 的名字、`struct inout_port` 字段顺序和 `inout_func_t` 签名；实现照 `mem.c` 写成区间表（最多 16 段） |
| DM 通用 | `core/dm.c`、`include/dm.h` | `dm_emulate_mmio` 按 `type` 分派到 `emulate_inout` 或 `emulate_mem`；未命中的端口日志带 `port` 字样 |
| DM x86 | `arch/x86/pci_conf1.c/.h`（新） | CF8 / CFC 处理函数；`x86_pci_init`：`init_pci` 用布局的 PCI 窗口，hostbridge 放 slot 0，注册两段端口 |
| DM x86 | `core/main.c`、`arch/x86/launch.c`、`x86_boot.h` | `--kernel` 时先检查 HSM minor ≥ 3 再 `x86_pci_init`，并总是挂上 io_req 消费者；VM2 默认命令行改为 `X86_BOOT_PCI_CMDLINE`（去掉 `pci=off`），静态 VM 的 `X86_BOOT_LINUX_CMDLINE` 不变 |
| 构建 | `Makefile`、`arch/x86/Makefile` | `inout.c` 进 DM 通用源；`pci_core.c`、`hostbridge.c`、`pci_conf1.c` 只进 `dm-x86`；`pio_fwd.o` 进 x86 hypervisor |
| 测试 | `tests/host/` | 新增 `pci_conf1_test`（106 项）、`x86_pio_fwd_test`（19 项）；`io_req_test` 加 PIO 发布；`dm_test` 加按类型分派（含未知类型）；`vmmapi_test` 加 1.2 HSM 回退；`tests/svm/cases/hcall.c` 的 minor 断言；`dm_x86_load_test` 改断言新命令行；版本断言 1.2 → 1.3（host、SVM hcall、两个 Linux gate） |
| 门禁 | `tests/run_x86_linux_test.py` | VM2 的 CF8 探测与 hostbridge 两行；VM2 启动前后 `hsm-upcall` 计数增长；DM 退出行 `io_req N unhandled 0 hsm N`，N > 0 |
| 镜像 | `tests/linux-gate.sha256`、`tests/x86-linux-gate.sha256` | 两边 initramfs 第 2 行重钉（hsm.ko、hsm_test、DM 都变了）；内核未变 |

## 结构

```mermaid
classDiagram
    class svm_c {
        do_ioio()
        vcpu_arch_io_complete()
    }
    class pio_fwd {
        x86_pio_forward(v, acc) bool
        x86_pio_take(v) u32
        x86_pio_in_rax(rax, size, data) u64
    }
    class io_req {
        io_req_publish(page, idx, mmio, polling)
        io_req_publish_pio(page, idx, pio)
    }
    class inout {
        register_inout(iop)
        unregister_inout(iop)
        emulate_inout(ctx, req)
    }
    class pci_conf1 {
        x86_pci_init(ctx)
        conf1_addr_io()
        conf1_data_io()
    }
    class pci_core {
        init_pci()
        pci_emul_add()
        emulate_pci_cfgrw()
    }
    svm_c --> pio_fwd : 厂商中立部分
    pio_fwd --> io_req : PORTIO 请求
    pci_conf1 --> inout : 注册 CF8、CFC
    pci_conf1 --> pci_core : 配置读写
    note for svm_c "将来的 vmx.c 同样调用 pio_fwd，只换 RIP / RAX 的存取"
```

```mermaid
sequenceDiagram
    participant G as VM2 vCPU
    participant S as svm.c do_ioio
    participant P as pio_fwd
    participant H as VM0 HSM
    participant D as hyper-dm
    G->>S: IN/OUT 0xCFC（IOIO 退出）
    S->>S: pio_bus_dispatch 未认领
    S->>P: x86_pio_forward(v, acc)
    P->>P: io_req_publish_pio, io_wait, BLOCK_IO
    P->>H: vm_service_upcall（GSI 23）
    S->>S: RIP = EXITINFO2
    H->>D: IO_REQ_WAIT 交出请求（type = PORTIO）
    D->>D: emulate_inout → conf1_data_io → emulate_pci_cfgrw
    D->>H: IO_REQ_COMPLETE(value)
    H->>S: HC_IO_REQ_DONE
    S->>P: x86_pio_take(v) = 宽度
    S->>S: IN：RAX = x86_pio_in_rax(...)
    S-->>G: sched_wake_io，vCPU 继续
```

## 决定

- **D1 只转发 DM 拉起的 VM。** 静态 VM 没有 DM，它的端口一旦转发，vCPU 会永远阻塞。所以以 `load_order == VM_LOAD_POST_LAUNCHED` 为准，静态 VM 的未认领端口仍是空 ISA 总线（全 1）。
- **D2 发布 PORTIO 类型，不复用 MMIO 类型。** 端口号和 GPA 是两个地址空间：端口 0x60 和 GPA 0x60 不能撞到同一个设备。ACRN 的号段里 `PORTIO = 0` 本来就保留着，布局不变：`acrn_pio_request` 的 address / size / value 与 MMIO 请求同偏移，value 是 u32，在小端下与 MMIO 的 u64 低半重合。`acrn_pio_request` 显式带 `reserved1`（MMIO value 的高半，结构体共 32 字节，有静态断言），发布时置 0，不依赖编译器把调用方的填充字节清零（评审发现 3）。
- **D3 ABI 1.3：`hv_hsm_io_req` 尾部加 `type`。** 按 ADR-0035 规则 1，尾部新字段加大 ioctl size，只加 minor。新增的 io_req 类型值是号段里早就保留的，布局不变，所以不算规则 2 的“改 io_req 布局”。旧的 32 字节 ioctl 号继续服务：旧 DM 拿到端口请求会把它当成 64 KB 以下的 MMIO 地址，没有 DM 映射那里，结果就是空总线。反过来，新 DM 遇到 1.2 的 HSM 时，`vm_open` 记下 minor，`vm_wait_ioreq` / `vm_notify_request_done` 改用 32 字节调用，并把 `type` 置为 MMIO：旧 HSM 只有 MMIO 请求，而 0 会被当成端口（ADR-0035 规则 1，评审发现 1；`vmmapi_test` 覆盖）。`dm_emulate_mmio` 只认 PORTIO 和 MMIO 两个值，其他类型（比如 PCICFG）一律未命中（评审发现 2）。x86 DM 在 HSM minor < 3 时拒绝拉起 VM，否则 CF8 读回全 1，PCI 会悄悄消失。
- **D4 RIP 在分派之前移动；RAX 在完成时写。** `do_ioio` 先把 RIP 移到 EXITINFO2，之后才可能阻塞，所以不存在“已阻塞、RIP 还没动”的窗口（评审发现 5）。所有不停住 vCPU 的路径本来就要移动 RIP；本地端口处理函数（0xCF9、睡眠端口）不读 RIP。和 arm64 `mmio_forward` 不同：x86 的 IN 结果写进 RAX，OUT 不需要回写；Service VM 那边的 `vcpu_arch_io_complete` 只写 RAX。4 字节 IN 零扩展，1 / 2 字节 IN 合并，规则与本地端口相同，由同一个 `x86_pio_in_rax` 实现。
- **D5 x86 的厂商中立部分放 `arch/x86/common/pio_fwd.c`。** 按 ADR-0032 §5，用编译期 `X86=svm|vmx` 选择，不设运行期 ops 表。下面“Intel 侧”说明 VMX 怎么接。
- **D6 CF8 只认 4 字节访问。** 按 PCI Local Bus 3.0 §3.2.2.3.2，保留位 30:24、1:0 读出为 0。窄访问（比如 Linux type 2 探测的 `outb 0xCFB`）忽略，读出全 1，与 QEMU / bhyve 相同。CFC-CFF 访问寄存器 `(CF8 & 0xFC) + 端口低两位`；使能位为 0 时，这几个端口是空总线。
- **D7 DM 端口表照 `mem.c` 写成区间表，不照 ACRN 写成 64K 项的逐端口数组。** 只有少数几段，接口名字与签名和 ACRN 一致（ADR-0024）。
- **D8 VM2 默认去掉 `pci=off`，静态 VM 保留。** 静态 VM 没有 DM，探测 CF8 只会读回全 1，去掉 `pci=off` 只会白白多出几次退出。所以分成 `X86_BOOT_LINUX_CMDLINE`（静态）和 `X86_BOOT_PCI_CMDLINE`（DM），二者共用 `X86_BOOT_CMDLINE_BASE`。
- **D9 只转发 CF8–CFF。** 第一次门禁实测：把所有未认领端口都转发时，VM2 共发出 140391 个 io_req，其中 140014 个 DM 不认领，几乎都是 PIT 通道 2（0x42）。Linux 在 PIT/TSC 校准循环里轮询它，开机在 0.24 s 到 22.27 s 之间停了 22 s。ACRN 能全部转发，是因为它的 DM 模拟了 PIT、RTC 等设备；我们的 DM 只认 CF8–CFF，所以 hypervisor 也只转发这一段，其余照旧是空总线。`pio_fwd.c` 用 `ponytail:` 记下扩大的条件：DM 开始模拟旧式设备，或者 PCI0 有了 I/O 窗口。门禁断言 DM 的 `unhandled 0`，只要多转发了不该转发的端口就会失败。

## Intel 侧（ADR-0032 的评审问题）

| 步骤 | AMD（本切片） | Intel（VMX，以后移植） |
|---|---|---|
| 解码 IN / OUT | `EXITINFO1`：端口、宽度、方向、STR / REP | VMCS exit qualification（ACRN `pio_instr_vmexit_handler` 同样的字段） |
| 本地总线 | `pio_bus_dispatch` | 相同 |
| 转发 | `x86_pio_forward(v, &acc)` | 相同 |
| 移动 RIP | `EXITINFO2` | `GUEST_RIP + VM_EXIT_INSTRUCTION_LEN` |
| IN 写回 RAX | VMCB `RAX` | 保存的 GPR 帧里的 RAX（VMCS 没有 RAX） |
| 完成 | `vcpu_arch_io_complete` → `x86_pio_take` / `x86_pio_in_rax` | 相同，只换 RAX 的位置 |

VMX 只需要写解码、RIP 和 RAX 这三处，`pio_fwd.c` 不用动。
放弃的模式：x86 厂商 ops 表（Strategy），ADR-0032 已否决。这里只缺这三个寄存器存取点，为它们加一层间接不值得。

## 模式对照（GoF）

- **复用**：
  - DM 端口表 = `mem.c` 的区间表（同一个 Registry 形态）；
  - CF8 / CFC 是 `pci_core` 前面的 Adapter；
  - `x86_pio_forward` 照搬 arm64 `mmio_forward` 的发布、阻塞、upcall 三步。
- **放弃**：
  - 把 `do_ioio` 整体搬进 common 做 Template Method，等 VMX 真来了再看，现在只有一个后端；
  - 单独的端口 io_req 队列，复用同一页同一槽就够。

## 已知缺口

- **MMIO 转发**：BAR 的 MMIO 仍未转发（NPF 路径），是 DM-006/AMD 的事。`pio_pend` 只在 `io_wait.active` 时读，复位丢掉端口等待时会留下旧宽度；MMIO 转发上线时，发布处必须把它清零（`pio_fwd.c` 的 `ponytail:`，评审发现 4）。
- **字符串 I/O**：`INS` / `OUTS` / `REP` 仍按 `do_ioio` 的既有行为处理：打印一行，vCPU 停住（`VCPU_EV_OFF`），不转发。Linux 的 PCI 探测不用它们。
- **转发范围**：只转发 CF8–CFF（D9）。DM 将来模拟 RTC、PIT 等旧式设备，或给 PCI0 加 I/O 窗口时，要同时扩大 `pio_fwd.c` 的范围；这时也要把每个端口往返 DM 的开销算进开机时间。
- **svm.c 里其余的厂商中立逻辑**：本切片只把端口转发放进 `arch/x86/common`。CPUID/MSR、HLT、MMIO 完成、LAPIC timer 等仍在 svm.c，由 XL-021（H-270）下沉，排在 AMD-DM 出口之后。
- **CF8 锁存是 DM 全局的**：一个 DM 只服务一个 VM，所以没有问题。两个 vCPU 交替写 CF8 / CFC 本来就是 guest 的竞态，Linux 用 `pci_config_lock` 保护。
- **重启**：DM 重启 VM 时不重建 PCI 状态（hostbridge 没有 BAR，CF8 会被 guest 重写）。有可写 BAR 的设备上线时（DM-006/AMD）再处理。

## 验证

- `make host-test`：全部通过，新增与改动的测试见上表。
- `make test-x86-linux` 连跑 3 次：通过。VM2 的日志有 `PCI: Using configuration type 1 for base access` 和 `pci 0000:00:00.0: [1275:1275] type 00 class 0x060000`。DM 退出行是 `io_req 377 unhandled 0 hsm 377`，VM0 的 `hsm-upcall` 计数从 1 增到 378。upcall 计数也会因为 VM2 的 lifeline 事件增长，所以真正的证据是 DM 的 `io_req N`，以及 `unhandled 0`。
- `make test-x86`（7/7）、`check-arch-boundary`、`test-x86-stub`、`make test`、`make test-linux`：结果见 Linear H-267 的同步评论。
- 第一次门禁（转发全部未认领端口）的数字见 D9。

## 评审

风险等级 R2：vCPU 阻塞与唤醒的并发，加上公共 ABI 变更。gate ① 与 gate ② 合并，由独立子代理评审。结论 PASS-with-fixes，下面六条全部处理：

| # | 级别 | 发现 | 处理 |
|---|---|---|---|
| 1 | 重要 | 新 DM 总用 40 字节 ioctl，遇到 1.2 的 HSM 会得到 ENOTTY，违反 ADR-0035 规则 1 | `vmctx.abi_minor`；低于 3 时改用 `_V10` 调用并把 type 置为 MMIO；`vmmapi_test` 覆盖（D3） |
| 2 | 小 | type 0 是零值，却拿来做分派键；PCICFG 会落到 MMIO 表 | 只认 PORTIO、MMIO，其他类型一律未命中；`dm_test` 覆盖 |
| 3 | 小 | 结构体赋值会把调用方的 4 字节填充拷进 value 高半 | 显式 `reserved1`、静态断言 32 字节，发布时置 0（D2） |
| 4 | 小 | `pio_pend` 复位后会过期，MMIO 转发上线时会出错 | 注释改为 `ponytail:`，触发条件写明 DM-006/AMD |
| 5 | 小 | RIP 在阻塞之后才移动（评审核实安全，但需要推理） | 把 `rip_to` 提到分派之前（D4） |
| 6 | 小 | 文档：字符串 I/O 写错、评审节空着、D9 顺序；upcall 计数可能被 lifeline 事件撑高；`_V10` 路径没有测试 | 已改；upcall 的说明见“验证”；`_V10` 由 `vmmapi_test` 覆盖 |

评审确认没有问题的部分：阻塞、完成、回滚的协议（与 arm64 相同）；RAX 合并；CF8/CFC 解码（0xCF9 端口按起始地址匹配，抓不到 CF8 的 4 字节访问）；端口表的边界；D9；`pio_fwd.c` 里没有厂商专有的代码；arm64 只受版本号与链接 `inout.c` 的影响。

用户评审时指出“x86 只实现了 AMD，没有给 Intel 留位置”。本切片的处理是 D5 和“Intel 侧”表；svm.c 里其余的厂商中立逻辑另开 XL-021（H-270）。
