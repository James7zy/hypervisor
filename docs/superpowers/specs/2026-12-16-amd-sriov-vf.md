# AMD：SR-IOV VF 直通（HV-065 AMD 列）

关联：HV-065（Jira HV-290），ARM 列见 [arm-sriov-vf](2026-12-10-arm-sriov-vf.md)，
决策见 [hv064-sriov-decision](2026-12-09-hv064-sriov-decision.md)。前置：HV-064 x86 两列（develop 89f8aacf）。

## 审计结论（2026-12-16，develop 89f8aacf）

- **x86 的 Service VM 同样看不到 PCI。** VM0 以 `pci=off` 启动（x86_boot.h:52），不注册 0xCF8 处理
  （vm_x86.c:448-451），未认领的端口读全 1（vmexit.c:251-255），NPT 只映射它的 RAM 与 io_req 页
  （svm.c:183-200）。所以 PCI 在 x86 上也归 hypervisor 所有，**沿用 ARM 模型**：PF 经 pci_vdev 直通给一个
  VM（持有者），VF 从持有者借给 VM2（`pci_vf_lend`）。ACRN 的做法（Service VM 原生驱动 PF、hypervisor
  截获 VF Enable，见 ../acrn-hypervisor/hypervisor/dm/vpci/vsriov.c）要先给 Service VM 做完整 vPCI，放弃。
- **障碍：x86 配置空间只有机制一（CF8），到不了 0x100 以上**，SR-IOV 与 ACS 都在扩展空间。今天
  `scan_sriov`、`acs_on` 被 `numbering` 门控（common pci.c:194-197），x86 从不走到。
- 公共代码（`ext_cap`、`scan_sriov`、`pci_sriov_ctl`、pci_vdev 的 PF 视图与 VF 桩、`pci_vf_lend`、
  MSI-X 截获）在扩展空间可达后可直接用；`pci_place_bars` 的 VF 放置只适用于 hypervisor 编号的树。
- SeaBIOS 不分配 VF BAR（pciinit.c 无 SR-IOV 代码），须由 hypervisor 在固件布局下放置。
- 持有者的 Linux 只经 MMCONFIG 访问 0x100 以上，所以持有者需要 MCFG + E820 保留 + 访客 ECAM 处理。

## 设计模式

- MCFG 解析沿用既有的“纯函数表解析 + host 测试”形态（`vtd_tbl.c`、`amdvi_tbl`），不新造结构。
- 配置访问按偏移选机制（< 0x100 走 CF8，≥ 0x100 走 ECAM），在 `pci_cfg_read/write` 内部一处分支；
  不引入函数指针表（只有一种平台、两条路径，Strategy 是多余的间接层）。
- 访客 ECAM 处理与 cfg_port 共用同一个分发（既有 Template 形态），VF 桩回退同 arm64 `ecam_access`。

## 切片

| # | 内容 | 证据 |
|---|---|---|
| 1 | **hypervisor ECAM**：MCFG 解析；`pci_cfg_read/write` 把 ≥ 0x100 送 ECAM、< 0x100 仍走 CF8，无 MCFG 时扩展读返回全 1、写丢弃；把 `numbering` 门控换成“扩展空间可达”，x86 跑 `scan_sriov`（记录 PF、关 VF）与 `acs_on`。 | host：MCFG 解析、路由、ACS 接受/拒绝；q35 门禁日志 ECAM 行与 igb `SR-IOV, 8 VFs` 行；`pc` 门禁不变。 |
| 2 | **固件布局下放置 VF BAR**：VF BAR 为 0 的 PF，把各 VF BAR 阵列放在父桥内存窗口已用部分之上、4 GB 以下。 | host 测试；q35 启动日志。 |
| 3 | **x86 的 PF 持有者**：静态 VM 的访客 MCFG + E820 保留；访客 ECAM MMIO 处理；VF 桩回退；VM1 经构建开关的静态表持有 igb PF。 | host 测试；手工 QEMU。 |
| 4 | **借 VF 给 VM2**：assign/release 走 `pci_vf_lend`，`pt_one` 拒绝静态表点名 VF（`PCI_PT_EVF`），VF 的 vBDF 用功能 0。 | host 测试；手工 QEMU。 |
| 5 | **门禁**：x86 门禁内核加 PCI_IOV/ETHERNET/IGB=m/IGBVF=m（换镜像）；test-x86-dm 增加 svm 下的 SR-IOV 轮。Intel 列另行。 | 连跑 3 次。 |

## 第 1 片：hypervisor ECAM

### 做

1. MCFG 解析（新的纯函数，放 `arch/x86/common`）：36 字节头 + 8 字节保留 + 16 字节条目
   （u64 base、u16 segment、u8 start bus、u8 end bus）；只取 segment 0；畸形表拒绝。
2. `pci_cfg_read/write`：偏移 < 0x100 仍走 CF8，与今天逐位相同；≥ 0x100 且有 ECAM、bus 在范围内则读写
   ECAM；否则读返回全 1、写丢弃（今天是静默别名到 `off & 0xFC`，是潜在错误）。
3. 窗口在 4 GB 以下时用既有的 4 GB 恒等映射（mmu.c:5-8）；在 4 GB 及以上则不用 ECAM（`shortcut:`，
   有板子需要时再映射）。
4. 把 `scan_sriov`、`acs_on` 的 `numbering` 门控换成“扩展空间可达”（arm64 恒真；x86 找到 ECAM）。
   `pci_place_bars` 的 VF 放置仍只在 `numbering` 下。
5. 启动日志打印 ECAM 基址与总线范围（或“无 MCFG”）。
6. 门禁：q35 直通机器在 `pcie-root-port` rp9 后加一块 igb，只用于证明扩展空间可读：日志出现
   `SR-IOV, 8 VFs` 一行（VF 关闭、不分给任何 VM）。

### 不做

VF BAR 放置、PF 持有、VF 借出（后续切片）；4 GB 以上的 ECAM；多 segment。

### 验收

1. host-test；`make test-x86`（`pc`，无 MCFG）不回退。
2. `test-x86-dm`、`test-x86-linux` 在 svm/vmx 下出现 ECAM 行与 igb SR-IOV 行，其余计数不变。
3. 关卡② 8 项。

## RED 之后补定

RED（test 4e4889f6，重建后为 160f2fc7）：

- 日志格式：`x86: PCI ECAM at 0x%lx, buses %u-%u`（可用）、`x86: PCI ECAM: none (no MCFG), configuration space below 0x100 only`（pc）、
  `x86: PCI ECAM: MCFG not usable, ...`（表坏或无 segment 0 项）、`x86: PCI ECAM at 0x%lx: past 4 GB, not used`；
  SR-IOV 沿用通用的 `PCI: %x:%x.%u SR-IOV, %u VFs`。
- 只用 segment 0 的第一个合法 MCFG 项，窗口须整段落在 4 GB 恒等映射内（shortcut：超出则不用，需要时再为 ECAM 建映射）。
- 0x100 以下始终走 CF8，与改动前逐位一致；0x100 及以上只走 ECAM，总线不在窗口内或无 ECAM 时读全 1、写丢弃，
  绝不回落到 CF8（CF8 只有 8 位寄存器号，会别名到 0x00–0xFF）。
- 通用 pci.c 去掉 `numbering` 门控，`scan_sriov`/`acs_on` 在 x86 上无 ECAM 时靠全 1 读自然得空，arm64 行为不变。
- q35 PT 机器加 `rp9`（0:9.0，总线 2）+ igb，共 11 个功能（VT-d 下 10 个），未超 PCI_PDEV_MAX 32；既有 BDF/vBDF 不移位，
  igb 不分给任何 VM。
- Service VM 与访客的 NPT/EPT 都不映射 0xB0000000（见审计），ECAM 不会被 VM 直接触到。

## 第 1 片结果

- RED `4e4889f6`（重建后 `160f2fc7`）。第 1 轮 feat `bca9a580`、test `160f2fc7`：
    - 审查 PASS，2 个 minor：4 GB 检查会溢出，基址 0、不对齐的窗口也被接受；UC 的前提没写出来。
    - 另有 nit：偏移 ≥ 0x1000 没有拒绝；4 个存活变异。
    - 以上都在第 2 轮修掉；RED 的 8 个变异全部被抓到。
- 第 1 轮门禁跑过 3 项后开发暂停，被第 2 轮取代。
- 最终 feat `538d9dbe`、test `a8b776c4`（rebase 到 develop `04ede5d7`）：只有 feat 的 host-test、验收 4 项、关卡② 8 项全部通过。
    - q35 打印 `x86: PCI ECAM at 0xb0000000, buses 0-255` 与 `PCI: 2:0.0 SR-IOV, 8 VFs`，`pc` 打印 `none (no MCFG)`。
    - 两个 edu 的 BAR0 因 igb 占用窗口各下移 2 MB。
    - 见[报告](../../reports/2026-12-16-x86-ecam.md)。gate 镜像不变。
- 每个下行端口都有 ACS 的交换机后面的功能，x86 现在接受，只有 host 测试。第 2–5 片未做。

## 第 2 片：固件布局下放置 VF BAR

SeaBIOS 不给 VF BAR 分配地址（pciinit.c 无 SR-IOV 代码），`vfs_on` 遇到 VF BAR 为 0 会拒绝。

### 做

- 通用 `pci_place_vf_bars()`，x86 在 `pci_scan(false)` 之后调用：对每个桥读固件设好的内存窗口（0x20/0x22），
  按真实扫描记录算出窗口已用到哪里（其总线 [sec, sub] 上各功能落在窗口内的内存 BAR、子桥窗口、固件已整段
  放进窗口的 VF BAR 阵列——保留不动），再以“已用顶端”为起点、窗口末端为终点调用既有的 `place_bus_bars`。
- 模式：复用既有放置引擎（`place_bus_bars`、`place_slot`、`struct place`），只换起点、终点和 done 位；不引入新
  策略，arm64 的整树放置不在 x86 上运行。
- VF 阵列只放进非预取内存窗口，即使 VF BAR 是 64 位可预取（规范允许，并保证在 4 GB 以下，MSI-X 表读取需要）。
- 每个放置或保留的阵列打印所在窗口：`PCI: %x:%x.%u VF BAR%u 0x%lx, %u x 0x%lx, in %x:%x.%u's window 0x%lx-0x%lx used to 0x%lx: placed|kept`（`used to` 与结尾是第 2 轮加的）；
  放不下沿用 `does not fit, left unset`。
- shortcut：根总线上的 PF 没有桥窗口可读，打日志不放置；有板子把 PF 放在根总线时再读主桥 ACPI `_CRS`。

### 验收

host 测试（RED 918f2e9f，最终 test 957c46c5）；`test-x86-dm` 中 igb 的 VF BAR0、BAR3 各 8 × 0x4000、对齐、落在 0:9.0 窗口内且互不重叠；
关卡② 8 项。

## 第 2 片结果

- RED `918f2e9f`。第 1 轮 feat `2444a829`、test `a52c9c3f`：审查 PASS，2 个 minor，第 2 轮修掉：
    - 扫描表满时阵列可能与没被记下的设备重叠 → 表满不放置，打印 `table full`；
    - 门禁没有证明阵列避开 PF 自己的 BAR → 日志加 `used to`，门禁断言阵列不低于已用顶端。
- 已修的 nit：`window_used` 计入子桥的可预取窗口；补上 `shortcut:` 注释；加上“只有一部分在窗口内”的用例。
- 接受、不修的 nit：ROM BAR 不计入；`does not fit` 时寄存器留旧值；等价变异。
- 第 1 轮门禁只跑验收（全部通过），关卡② 留给第 2 轮。
- 最终 feat `70f11441`、test `957c46c5`：只有 feat 的 host-test、验收 6 项、关卡② 8 项全部通过。
    - igb 的 VF BAR0 / BAR3 放在 `0xfe244000` / `0xfe264000`，各 8 × 0x4000，在 0:9.0 的窗口里。
    - 见[报告](../../reports/2026-12-20-x86-vf-bars.md)。gate 镜像不变。
- 第 2 轮 delta 审查 PASS。接受 2 个存活变异作为测试缺口：`full = false` 重置；可预取窗口上限的高 32 位。
- 第 3–5 片未做。

## 第 3 片：x86 上的 PF 持有者

RED（test 162695c8）的设计，本片采纳：

- 模式：复用既有的 cfg_port 分派，抽成 `cfg_access`；访客 ECAM handler 是它的第二个入口（Adapter），对应 arm64
  `ecam_access`。不引入新的函数表。
- 访客 ECAM 窗口：0xBFF00000，1 MB，只含 bus 0，在 VM1 RAM 之外、PCI0 窗口正下方；NPT 不映射，走 MMIO 分派。
  MCFG 放在 DSDT 之后并 16 字节对齐，XSDT 由 2 项变 3 项；e820 加一项 type 2 保留（Linux 在无 DMI 时要求 MCFG 窗口
  被 E820 保留覆盖，否则 "not using ECAM"）。窗口不对齐、低于 RAM 顶、越入 PCI0 窗口或无 PCI0 时拒绝（-2）。
- 优先级：自有 vdev > watchdog 槽位（0:1e.0，只回应 0x100 以下；命中它就不查 VF）> VF 桩（只读，写丢弃）。两者只在 PF 位于
  0:9.0 且 VF 至少 21 个时才会落到同一槽位。ECAM 中无人回应的槽读全 1、写丢弃
  （没有 DM 接收）；0xCF8 上无人回应仍返回 -1 转交 DM。
- 静态表点名 VF 返回 `PCI_PT_EVF`，与 arm64 一致；运行期分配 VF 也返回 `PCI_PT_EVF`（第 2 轮审查加上），直到第 4 片经 `pci_vf_lend` 借出。
- **决定：用构建开关 `X86_PF_HOLDER` 让 VM1 的静态表点名 igb 2:0.0，只给 `test-x86-dm` 使用**（构建目录
  `$(X86_BUILD_DIR)-pf`）。不采用“运行时设备不存在就跳过”：那会让 `pci_pt_check` 悄悄接受点名了不存在设备的静态表，
  破坏其静态契约（今天 ENODEV 拒绝该 VM），板表笔误也会被放过。
- 门禁证据不换内核：VM1 内 lspci 见 igb，config 大小 4096，0x100 处为指向 0x160 的扩展头、0x160 处为 SR-IOV，TotalVFs 8，VF BAR 与启动日志一致；
  经 sysfs config 写 NumVFs/Control 打开、再关闭 VF Enable，读回来自设备本身（经 `pci_sriov_ctl`）。

## 第 3 片结果

- RED `162695c8`。第 1 轮 feat `20de792e`、test `15e1890d`：审查 PASS，1 个 minor 和几个 nit，第 2 轮全部采纳。
    - minor：运行期可以分配没借出的 VF → 一律拒绝（`PCI_PT_EVF`）。
    - nit：分派顺序的措辞；门禁加 rescan 看到 VF 桩；`vm_configs.c` 的注释；第 4 片要注意 `ext_write` 忽略 VM1 写的 VF BAR 地址。
- 第 1 轮门禁跑完验收 6 项后停下，由第 2 轮取代。
- 最终 feat `fb08d1e6`、test `95624476`：只有 feat 的 host-test、验收 6 项、关卡② 8 项全部通过。
    - VM1 在 00:09.0 看到 igb：经 MCFG 的 ECAM 读到 config 4096、0x160 处的 SR-IOV、8 个 VF；VF Enable 打开后 rescan 找到 00:19.0、00:1a.0 的 VF 桩，关掉后读全 1。
    - x86 initramfs `c0296961` → `ee7be213`，只换 `bin/hyper-dm`（`7e1f3df5` → `0767fc78`）。
    - 见[报告](../../reports/2026-12-20-x86-pf-holder.md)。
- 第 4–5 片未做。

## 第 4 片：把 VF 借给 VM2

RED（test 057f2ac3）的设计，本片采纳：

- 模式：复用 arm64 的借出路径。公共原语 `pci_vf_lend` 记录所有权（`s->lent`），借出期间的 VF Enable 关闭经 `off_due`
  延后。x86 的 `vm_arch_dev_assign` / `vm_arch_dev_deassign` 和新增的 `x86_vm_pt_release` 是它的第二个调用方，与 arm64
  `pt_pci_dev_assign` / `pt_pci_dev_deassign` / `pt_pci_vm_release` 一一对应。不新增函数表或抽象；不搬 arm64 `guest_bdf`
  的换槽逻辑。
- VF 的 vBDF 取根端口槽位的功能 0（Linux 不探测缺少功能 0 的槽位，VF 也没有 INTx）。~~同一槽位的第二个 VF 被拒绝
  （`shortcut:`，一个 VM 拿同一 PF 的两个 VF 时再改成换槽）~~（2026-12-24 补：已修复，见[报告](../../reports/2026-12-24-x86-two-vfs.md)）。
- VF BAR：VM2 经通常的 `bar_op` 路径映射 VF 记录里的切片，GPA = HPA；切片由第 2 片放置，`vfs_on` 在 VF Enable 时填入。
  VM1 写的 VF BAR 地址被 `ext_write` 忽略，不影响 VM2。
- 拒绝条件：静态表点名 VF → `PCI_PT_EVF`；目标 VM 持有其 PF → EPERM；VF 未开、超出 NumVFs、未解码或已借出 → EBUSY；
  借出后记录换了 BDF（VF Enable 关后重开）→ 归还并 EBUSY；IOMMU 或 BAR 映射失败 → 归还。第 3 片的“运行期一律 EVF”
  shortcut 随之移除。
- 持有者一侧全是公共代码：借出期间 VF Enable 关闭被延后，NumVFs 写入被丢弃，被借出 VF 的桩从 VM1 视图消失；归还时补做
  延后的关闭。
- 信任模型：借出期间持有者 VM1 仍能经 PF 自己的 BAR 干扰 VF（igb CTRL.RST、mailbox）；配置空间里的复位（FLR、D3hot→D0、
  AF FLR）被共用的 `pci_vdev` 挡住。这是 SR-IOV 通常的信任模型（PF 驱动被信任），arm64 相同。
- 销毁：svm.c、vmx.c 的 `vm_arch_destroy` 在 NPT 拆除后调用 `x86_vm_pt_release`（quiesce、释放 IOMMU RID、归还）。
- 门禁不换内核、不换 DM：VM1 打开 VF 后，实时 VM2 以 `--pt 0x280` 启动，VM2 内 lspci 见 `00:09.0 8086:10ca`；借出期间
  VM1 关不掉 VF Enable；VM2 销毁后延后的关闭生效；`hsm_test` 覆盖 deassign 与“VF 关闭时被拒绝”。

## 第 4 片结果

- RED `057f2ac3`。feat `16d328b9`，测试第 1 版 `c39d3eff`：只有 feat 的 host-test、验收 6 项、关卡② 8 项全部通过。
- 审查 PASS，1 个 minor 和 3 个 nit：
    - minor：VTSTATUS 检查接受全 1 → 测试提交 amend 成 `09cd5e7b`，拒绝 `0xFFFFFFFF`；定向重跑 host-test 与 `test-x86-dm`（svm、vmx）通过。
    - nit（接受，不修）：第二次 assign 的 EBUSY 没钉死来源、借给第二个 VM 没测；`pci_vdev_assign` 失败路径没测；PF BAR 的干扰（见上面的信任模型）。
- 门禁里 VM2 在 00:09.0 看到 VF 2:10.0（8086:10ca），BAR0 `0xfe244000`（GPA = HPA），VTSTATUS `0x00000000`。
    - 借出期间 VM1 关不掉 VF Enable；VM2 销毁后 VF 归还，延后的关闭生效。
- DM 与镜像不变。见[报告](../../reports/2026-12-21-x86-vf-lend.md)。第 5 片未做。

## 第 5 片：真实驱动下的 SR-IOV 门禁

RED（test 6deb66b5）的设计，本片采纳：

- **决定：一个 x86 门禁内核**（不像 arm64 那样另起一个 PCI_IOV 内核——arm64 现在也只用一个）。x86-linux.config 打开
  `PCI_IOV ETHERNET NET_VENDOR_INTEL`，`IGB=m IGBVF=m`；x86_64_defconfig 默认开启的各网卡驱动全部 `=n`。ETHERNET 当初
  关闭是因为内建 E1000E 会抢在门禁的 e1000e_msix.ko 之前绑定直通给 VM2 的 e1000e（2026-12-16 x86 gate kernel net 报告），
  这个理由仍成立，所以内建网卡驱动继续关闭。i2c-algo-bit/igb/igbvf 三个模块放进内外两层 initramfs 的 /lib；平铺的 /lib
  不会自动加载它们。DM 不变（0767fc78）。代价：内核重建、六个树外模块重建、两行 pin 都变。
- 门禁 `sriov_round`（svm，接在 `vf_round` 之后）：VM1 加载 igb、链路起来后 `sriov_numvfs=2`（autoprobe 0）；DM 以
  `--pt 0x282` 把 VF 1 借给实时 VM2；VM2 加载 igbvf，carrier=1（需要经 mailbox 得到 PF 应答），3 个 MSI-X 向量都有中断；
  VM2 ping VM1 的 PF；借出期间 VM1 读该 VF 为全 1；VM2 销毁时 quiesce、归还；VM1 `sriov_numvfs=0`、`rmmod igb`，内核日志
  无 WARNING/BUG。原始写入的 `vm1_pf`/`vf_round` 保留：它们覆盖驱动永远不会走的拒绝路径。
- vmx 本片不跑驱动轮（Intel 列另行，已在下面的“Intel 列：VT-d 下的驱动轮”补上）。
- 验收：先用候选镜像（不换 pin）在 D 上跑 test-x86-dm svm 3 次 + test-x86-linux svm/vmx，全部通过后再按换镜像流程安装、
  重新 pin，然后跑完整门禁。

## 第 5 片结果

- RED `6deb66b5`：用候选镜像（命令行覆盖、不换 pin）在 D 上试跑 6 项，全部通过。之后按换镜像流程安装、重新 pin，测试提交 amend 成 `5585ceae`。
- 决定：pin 记录试跑过的那份字节（bzImage `9372e9dd`、initramfs `b1aac552`）。重新构建因构建路径与时间戳会得到不同的 bzImage，`.config` 与模块相同。
- 关卡②（`5585ceae`，pin 住的镜像）：验收 6 项、关卡② 8 项全部通过。`sriov_round` 在 4 次 svm 运行里都通过，中断数 32 / 32 / 31 / 31。
- 审查 PASS，只有 nit，不修：
    - VM2 的 igbvf dmesg 没查 WARNING；
    - VM1 里留着 autoprobe 0 与 i2c-algo-bit；
    - `vf_round` 的 VTSTATUS 读取与驱动轮重复。
- 见[报告](../../reports/2026-12-21-x86-sriov-gate.md)。没有 hypervisor 或 DM 改动。

## AMD 列收尾

5 片交付的内容：

| 片 | 交付 | 报告 |
|---|---|---|
| 1 | hypervisor 经 MCFG 的 ECAM 访问扩展配置空间；x86 记录 SR-IOV PF、打开 ACS | [x86-ecam](../../reports/2026-12-16-x86-ecam.md) |
| 2 | 在固件布局下放置 VF BAR 阵列 | [x86-vf-bars](../../reports/2026-12-20-x86-vf-bars.md) |
| 3 | 静态 VM1 经访客 ECAM 窗口（MCFG + E820）持有 igb PF | [x86-pf-holder](../../reports/2026-12-20-x86-pf-holder.md) |
| 4 | 把 VF 借给 DM 拉起的 VM2 并归还（复用 arm64 的借出路径） | [x86-vf-lend](../../reports/2026-12-21-x86-vf-lend.md) |
| 5 | 真实 igb / igbvf 驱动下的门禁轮（svm） | [x86-sriov-gate](../../reports/2026-12-21-x86-sriov-gate.md) |

带下去的已知缺口：
- ~~Intel / VT-d 的驱动轮（Intel 列）；~~ 已解决，见下面的“Intel 列结果”；
- ~~一个 VM 拿同一 PF 的两个 VF（同槽第二个 VF 被拒）~~（2026-12-24 补：已修复，见[报告](../../reports/2026-12-24-x86-two-vfs.md)）；
- PF BAR 的信任（借出期间持有者仍能经 PF 的 BAR 干扰 VF）；
- VF BAR 只放进内存窗口；
- 根总线上的 PF 不放置 VF BAR；
- 访客 MCFG 只含 bus 0；
- `check-commit-message` 不接受 `[build]` 领域。

## Intel 列：VT-d 下的驱动轮

RED（test 866f3653）的设计，本片采纳：

- `sriov_round` 在 `--vmx`（q35 + intel-iommu）下原样运行：去掉“svm only”跳过，日志里的 IOMMU 名按后端写（AMD-Vi / VT-d）。
  PF 2:0.0（VM1 静态持有）与借给 VM2 的 VF 1 2:10.2 经 VT-d 上下文表项做 DMA，MSI-X 经按源 ID 校验的 IRTE。
- 镜像与断言和 svm 相同。VM2 没有 vIOMMU，所以它的 MSI-X 行仍是 `PCI-MSIX-`。
- 两个后端都新增一条断言：驱动轮期间 hypervisor 日志里没有 IOMMU 拦截的报告。`IOMMU_BLOCKED` 一张模式表覆盖两种 IOMMU：`dma`（`IOMMU: DMA blocked`，两个后端的 `iommu_fault`）、`intr`（`VT-d: interrupt blocked`）、`event`（AMD-Vi 非缺页事件）、`ovf`（`VT-d: fault records overflowed` 或 `AMD-Vi: event log overflowed`，每次运行只打一次）。QEMU 的 AMD-Vi 不记录 DMA 故障（ADR-0043），所以 svm 上 `dma` 恒空，只有 `event` 有意义。
- 预算守卫代替原先“只打印前 8 条”的上限说明：驱动轮开始时先断言 `iommu_budget_ok`，即之前的日志里每一类都少于
  `IOMMU_LOUD = 8` 条（与 `IOMMU_FAULT_LOUD` 相同：每类先打 8 条，之后每 1024 条打 1 条），且没有溢出通知；否则驱动轮期间
  “没有拦截”就证明不了什么。
- 预期不改 hypervisor 和 DM。验收：D 上 `test-x86-dm` vmx 连跑 3 次，再跑关卡②。

## Intel 列结果

- test `9125450f`（RED `866f3653` amend 而来）。hypervisor、DM、镜像都不变。
- 第 1 轮（`866f3653`）：验收 4 项全部通过（`test-x86-dm` vmx ×3、svm），之后按计划停下。
- 第 2 轮（`9125450f`）：验收 6 项、关卡② 8 项，共 14 项全部通过。
- `sriov_round` 的数字：

| 运行 | /init | 中断 |
|---|---|---|
| vmx #1 | 3 s | 34 |
| vmx #2 | 5 s | 32 |
| vmx #3 | 3 s | 34 |
| vmx，关卡② | 5 s | 28 |
| svm（验收 / 关卡②） | 8 s | 32 / 31 |

- 驱动轮开始前的预算：
    - vmx：`dma` 3 条，都是有意的 edu 探测（dev 0x30 两条、dev 0x100 一条），`intr` 0，溢出 0；
    - svm：0。
  - 驱动轮期间两个后端都是 0。
- 计数：
    - `test-x86-dm` 的 unhandled 都是 0：vmx 用户态 io_req 6215–6226、raised 49–53、vhost 那次 io_req 3955–3959；svm 6270 / 6276、raised 64 / 68、vhost 4002 / 4006；
    - xlin：svm `2323 / 2462`，vmx `2309 / 2450`（unhandled 1，与以前相同）。
- `make test` ALL PASS；`test-x86` 两个后端各 11 项全部通过。
- 见[报告](../../reports/2026-12-21-vtd-sriov-drivers.md)。至此 HV-065 的 Intel 列完成，ARM、AMD、Intel 三列全部完成。
