# HV-027/AMD：PCI BAR 直通进 NPT 与配置空间访问

**状态**：完成，评审结果见下文。
**Linear**：H-273（父票 HV-027 / H-146）。**批次**：AMD-Passthrough 第四张。前置票：XL-022（主机 PCI，H-271）、HV-028/AMD（AMD-Vi，H-272）。
**架构覆盖**：代码都在 `arch/x86/common`，Intel 直接共用；只用到后端已有的 `vm_arch_mem_region`（NPT ↔ EPT）。**ARM 对应**：HV-027/ARM（平台设备 MMIO）。

## 范围

| 做了 | 没做（理由） |
|---|---|
| 设备的内存 BAR 按 GPA = HPA 映射进所属 VM 的 NPT，UC、不可执行；在 `iommu_assign` 之后做，失败就不启动这个 VM | I/O BAR：guest 的端口访问照旧不认领（Linear 票的“不做”） |
| `pci_pt_check` 拒绝不是整页的内存 BAR（`PCI_PT_EPAGE`）：NPT 只能按页映射，半页里可能是别的设备的寄存器。HPA 一侧也检查：BAR 不能压在任何静态 VM 的后备 RAM 上，也不能和别的设备的 BAR 重叠 | 检查同页的其他设备后再映射小 BAR：`shortcut:` 注释写明触发条件 |
| 有直通设备的 VM 注册 0xCF8–0xCFF：0xCF8 的地址锁存只认 dword 访问，0xCF9 的复位端口先注册、保持原样 | 扩展配置空间（≥ 0x100）、ECAM：guest 没有 MCFG，机制一也到不了 |
| 自己的设备经 `pci_vdev` 过滤：读来自设备；BAR 写全 1 后读到大小掩码，别的写不生效；ROM BAR 读 0；命令寄存器只放行 Memory Space、Bus Master、INTx Disable，状态半字从不写（RW1C，所以 guest 清不掉设备的错误位）；头部其余写丢弃；能力区（0x40 起）按原宽度透传，但 PCIe Device Control 的 Max_Payload_Size、Phantom Functions 和 Device Control 2 的 ARI 保持设备的值；打开 Memory Space 时把 BAR 写回检查过的地址 | MSI / MSI-X 能力的模拟：guest 打开的 MSI 被 AMD-Vi 中止（ADR-0043 修订），中断走 INTx（HV-019/AMD） |
| 其他 BDF 读全 1、写丢弃；没有直通设备的 VM 不注册这组端口，行为不变 | DM 拉起的 VM 的直通 |
| | FLR：Linear 票没有列入；QEMU 的 edu 没有 FLR，gate 也测不了。销毁重建或复位后，设备不复位，影响只在本 VM 内（ADR-0043 已写明）。记为已知缺口，留给真机直通开始之前。2026-12-26 补：~~影响只在本 VM 内~~ 对运行期分配的 function 不成立；静默时已做 FLR，见[直通设备复位](2026-12-26-pt-device-reset-on-reboot.md) |
| | Memory Space 关掉时 BAR 仍映射在 NPT 里：guest 这时访问得到 UR，有些平台的 firmware-first AER 会把它升级成主机级错误（VFIO 因此撤掉映射）。QEMU 上没有影响；真机直通开始之前要处理 |
| | 不拒绝类代码 0x06（桥类）的 type 0 功能：真机 AMD 的 0:18.x 北桥功能属于这一类，它们 0x40 以后的寄存器管 DRAM 和 MMIO 路由。分给 VM 是配置错误，但目前没有拦。真机直通开始之前，在 XL-022 的扫描里记下类代码并拒绝 |
| | `vm_reset` 不清配置端口的状态（`shortcut:` 注释）：guest 在探测 BAR 的中途复位，重启后的 guest 会把这个 BAR 读成掩码一次 |
| | 带直通设备的 Linux VM：Linux VM 以 `pci=off` 启动；没有 DMI 时，Linux 的 type 1 探测要求总线 0 上有 host bridge 或 VGA；桥后面（总线号不为 0）的设备，guest 根本枚举不到。直通给 Linux VM 时再做 |

**决定：BAR 读到的是物理地址，不做虚拟 BAR。** XL-022 已按 GPA = HPA 做了重叠检查。ACRN 给预启动 VM 的是虚拟 BAR，需要在 guest 改 BAR 时重映射，这正是 Linear 票列为不做的“BAR 重定位”。
大小探测必须模拟：只把 BAR 设为只读的话，Linux 写全 1 后读回的是基址，会把 1 MB 的 BAR 算成 2 MB（取最低置位）。

**决定：能力区透传，三处例外。** 能力区里大多数写只影响这个功能自己，MSI 的地址和数据由 IOMMU 兜底。隐藏能力链会让 guest 把 PCIe 设备当成传统 PCI，改动更大，好处只是 MSI 能更早失败。（2026-12-28 补：MSI / MSI-X 早已改为影子（ADR-0044）；没有影子的那些现在读成 Null Capability，链和其余能力不变，见 [spec](2026-12-28-msix-unfit-table.md)。）
有三处会影响到这个功能之外，所以保持设备原值（与 VFIO 的做法相同）：
- Max_Payload_Size 超过上游端口的能力时，设备发出的 TLP 会被当成畸形包，这可能让整台主机出错；
- Phantom Functions 会让设备多出请求方 ID；
- ARI Forwarding。

guest 自己发起的功能复位（FLR、D3hot 回到 D0）会清掉 BAR。所以 guest 打开 Memory Space、而硬件上它原来是关着的时候，先把 BAR 写回检查过的地址（ACRN vpci 的做法）。BAR 由此仍然“不会移动”。

模式：
- `pci_vdev` 是配置空间的 **Protection Proxy**：guest 看到的接口和设备一样，读写都先过规则。
- 端口分发复用已有的 `pio_bus`（first match），所以只需要先注册 0xCF9、后注册 0xCF8–0xCFF。
- BAR 映射复用 `vm_arch_mem_region`，也就是 HSM 的 MEM_REGION 用的同一个入口，没有另写 NPT 代码。
- 放弃的方案有两个：
  - 复用 DM 的 `pci_core`：它属于用户态 DM，结构是模拟设备的 vPCI，不是直通过滤。
  - 抽出“配置空间 ops 表”：只有一种 vdev，所以不需要 Strategy。

```mermaid
sequenceDiagram
    participant G as VM1 guest
    participant S as svm.c
    participant X as vm_x86.c cfg_port
    participant P as pci_vdev.c
    participant D as edu 0:4.0
    Note over S,X: vm_arch_create 最后：iommu_assign，然后 map_bars（GPA = HPA，UC）
    G->>S: out 0xCF8 = 0x80002010（IOIO 退出）
    S->>X: pio_bus_dispatch → cfg_port：锁存
    G->>S: out 0xCFC = 0xFFFFFFFF
    S->>X: cfg_port
    X->>P: pci_vdev_write(BAR0)：记下“正在探测”，不写设备
    G->>S: in 0xCFC
    X->>P: pci_vdev_read(BAR0)
    P-->>G: 0xFFF00000（1 MB 掩码）
    G->>D: mov (BAR0)：NPT 已映射，不退出
    D-->>G: 0x010000ed
```

## 测试

- `tests/host/x86_pci_vdev_test.c`，28 条断言，假设备的配置空间是一个数组，覆盖：
  - 32 位、I/O、64 位 BAR 的大小探测，以及没有实现的 BAR；
  - BAR 改不了；非 dword 的 BAR 写和 ROM BAR 的写都不到设备；
  - 命令寄存器：dword、字、单字节写，以及只写状态半字；
  - 头部其余写丢弃，能力区按原宽度透传；
  - Device Control 的三个保留字段，以及 FLR 后打开 Memory Space 时写回 BAR。
- `x86_pci_test` 加了 7 条：
  - 小于一页和不按页对齐的 BAR 被拒绝，I/O BAR 不受限制；
  - BAR 压在静态 VM 的后备 RAM 上，或者和别的设备的 BAR 重叠，都被拒绝。
- `iommu_test` 加了 3 条：前 8 次故障打印，第 9 次不打印，第 1024 次打印并带总数。
- `make test-x86` 的 `pt.txt`：VM1 换成新的测试 guest `pt1`，经配置端口检查：
  - edu 的 ID；
  - 0:0.0 读全 1；
  - BAR0 的大小探测和恢复；
  - BAR0 改不了；
  - 命令寄存器的掩码（翻转 I/O Space 和 SERR#）；
  - ROM BAR 读 0；
  - 0xCFE 的字访问和 0xCFD 的字节访问读到 ID 的对应字节；
  - 锁存值没有使能位时读全 1。

  然后映射 3–4 GB，直接读 edu 的识别寄存器（0x010000ed），再写读活性寄存器。全部通过时 `x1=0x10000ed`。BAR 没映射的话，vCPU 会因 NPF 停下，打印不出 done 这一行，而 hypervisor 也没有 edu 的模型能答出这个值。这就是验收要求的“访问不产生 NPF 退出”：用 done 行和读到的值来证明，而不是用计数器。
  最后读 BAR 后面紧挨着的 1 MB 处，必须得到 `SVM NPF: VM1 gpa=0xfe900000`，证明只映射了 BAR 本身。
- 变异检查（每一项都让 gate 失败）：
  - 命令掩码放开到 0xFFFF 时，x1 带上失败位 0x10；
  - 不映射 BAR 时，VM1 因 `SVM NPF gpa=0xfe800000` 停下；
  - 偏移不带字节通道时，x1 带上失败位 0x80；
  - 不检查使能位时，x1 带上失败位 0x100。

## 独立评审（关卡②，R3）

结论：approve with changes。评审没有找到能让 VM1 碰到别的 VM 的内存、主机内存或别的设备 MMIO 的路径，无论经由 BAR 映射还是配置端口。
另外确认了一点：`npt_map` 拒绝覆盖已有映射，所以 BAR 如果压在 Service VM 的 io_req 页上，建 VM 会失败，不会悄悄形成别名。这也就以“失败即安全”的方式补上了 XL-022 的已知缺口 m3。

| 发现 | 处理 |
|---|---|
| M1 guest 现在能让设备不停地出故障，每条故障打印一行，会占住串口和 `print_lock` | `iommu_fault` 打印前 8 次，之后每 1024 次一行并带总数；AMD-Vi 的其他事件同样处理；host-test 覆盖 |
| M2 guest 发起的 FLR / D3hot→D0 会清掉 BAR，之后打开 Memory Space，设备就在没检查过的地址上解码 | Memory Space 从关到开时写回 BAR（ACRN vpci 的做法）；host-test 覆盖 |
| M3 Max_Payload_Size 透传：超过上游端口的能力时，可能让整台主机出错 | DevCtl 的 MPS、Phantom Functions 和 DevCtl2 的 ARI 保持设备的值（同 VFIO）；host-test 覆盖；spec 里“只作用于自己”的说法改正 |
| m1 HPA 一侧没有检查：别的设备的 BAR、别的 VM 的后备 RAM；桥类功能 | 加上这两项检查和 host-test；桥类列入已知缺口 |
| m2 Memory Space 关掉时 BAR 仍映射 | 已知缺口，写明真机上的触发条件 |
| m3 `vm_reset` 不清锁存值和探测状态 | `shortcut:` 注释，已知缺口 |
| m4 没有测到字节通道、使能位和“只映射了 BAR” | `pt1` 加上字和字节访问、未使能的锁存值、BAR 之后的 NPF；做了变异检查 |
| n1 注释说偏移自然对齐，但没有检查 | `cfg_port` 拒绝不对齐的访问（读全 1） |
| n2 锁存值的 30:24 位被忽略（AMD 的扩展寄存器选择） | 这些位不为 0 时按“不存在”处理 |
| n3 状态位写 1 清除的写被丢弃 | 写进范围表 |
| n4 带直通设备的 Linux VM 还不能用 | 写进“没做”一栏 |
| n5 不检查隔离组（多功能兄弟、没有 ACS 的交换机） | 写进 ADR-0043 |

## 门禁

见 Linear H-273 的收口评论。
