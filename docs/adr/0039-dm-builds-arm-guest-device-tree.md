# DM 在运行期为 ARM guest 生成设备树，布局与 hypervisor 配置逐项对照

> **Status:** Accepted（架构师，2026-12-02；关卡①设计评审 approve with changes，已并入）。**归属:** DM-004/ARM（[H-241](https://linear.app/jamestam/issue/H-241)），批次
> DM-Core 动态部分。**前提:** [[0038-dm-launched-vm-ram-from-service-vm]]。

ADR-0038 让 DM 给 post-launched 的 VM2 提供 RAM，但 VM2 还没有设备树：静态 VM 的 DTB 在构建时由 `guest/qemu_virt.dts`
按 `HV_VM` 编出、由 QEMU 装到 `BOARD_LINUX_DTB_PA`。DM 拉起的 VM 的 RAM 由 DM 分配，bootargs 与 initrd 由 DM 在
拉起时决定（DM-002/ARM），DM 模拟的设备（virtio-mmio）也只有 DM 知道（DM-005），所以 guest 的硬件描述该由 DM 出——这是 ACRN DM 在运行期生成 e820 / ACPI 表（`sw_load`、`acpi.c`）在
ARM 上的对应物，kvmtool / crosvm 也在运行期写 FDT。另一方面，vCPU 的入口 PC 和 `x0`（DTB 地址）今天由 hypervisor 的
`vm_configs[2]` 在 vCPU 复位时设置（HSM-002 没有 vCPU 寄存器 ioctl），GIC、PL011 的窗口由 hypervisor 的 vGIC / vuart
提供：DM 的布局必须与这些配置一致，而两边不共享头文件。

**Decision:** DM 用一个约 150 行的扁平设备树写入器（Builder：开节点、写属性、关节点、收尾）在运行期为 ARM guest 生成
DTB，内容来自 DM 的布局表（`devicemodel/arch/arm64/guest_layout.h`），memory 节点等于 DM 实际分配的 RAM。布局里凡是
hypervisor 也定义的值都由 host 测试直接对照：RAM 窗口、入口、DTB 地址对 `vm_configs[2]`，vCPU 数对 `VCPUS_PER_VM`，
GICD / GICR / PL011 地址与中断号对 `board.h`；树本身与 `guest/qemu_virt.dts`（`HV_VM=2`）逐节点比较；Linux gate 让最小 guest 从 `x0` 读出 FDT 魔数，证明 DM 放 DTB 的地址就是 hypervisor 交给 guest 的地址。

```mermaid
flowchart LR
    L["DM 布局表<br/>guest_layout.h"] --> B["guest_fdt_build()<br/>Builder"]
    R["DM 分配的 RAM 大小"] --> B
    B --> D["DTB 写进 VM2 RAM<br/>0x4200_0000"]
    C["hypervisor vm_configs[2]<br/>entry / bootinfo_ipa"] -->|"vCPU 复位：PC、x0"| G["VM2"]
    D --> G
    L -. "host 测试逐项比较" .- C
    L -. "host 测试逐项比较" .- BH["board.h"]
    B -. "host 测试逐节点比较" .- DTS["qemu_virt.dts（HV_VM=2）"]
```

## 规则

1. **布局（guest IPA，VM2；与 Linux VM 同一布局）**：

   | 区域 | IPA | 大小 | 提供者 |
   |---|---|---|---|
   | GICD | `0x0800_0000` | 64 KB | hypervisor vGIC |
   | GICR | `0x080A_0000` | 128 KB × vCPU 数 | hypervisor vGIC |
   | PL011 | `0x0900_0000`，SPI 1 | 4 KB | hypervisor vuart |
   | virtio-mmio 槽 | `0x0B00_0000` + n × `0x200`，SPI 65 + n | 每槽 `0x200` | DM（未映射，陷入转发） |
   | RAM | `0x4000_0000` | DM 分配，≤ 窗口 128 MB | DM（ADR-0038） |
   | Image | RAM + 0（2 MB 对齐基址 + `text_offset` 0；DM-002/ARM 修订，原为 `+0x8_0000`） | 至 DTB 之前 | DM-002/ARM 装入 |
   | DTB | RAM + `0x200_0000` | ≤ 2 MB（Linux 上限）；RAM 至少要盖住它 | 本票 |
   | initrd | RAM + `0x400_0000` | 至 RAM 末尾 | DM-002/ARM 装入 |

   DM-002/ARM 要检查 Image 头的 `image_size` 在 DTB 之前结束，initrd 要求 RAM 大于 `0x400_0000`。
   io_req 共享页不在 guest IPA 里：它是 hypervisor 的页，只映射给 Service VM（HSM 经 mmap 交给 DM），VM2 看不到，布局不为它留洞。
2. **设备树内容**与 `guest/qemu_virt.dts` 给 VM1 的节点同构：根（`linux,dummy-virt`）、`chosen`（bootargs、
   `stdout-path`、可选 initrd 范围）、`memory@40000000`（DM 的 RAM）、`psci`（hvc）、`cpus`（vCPU 数个，`reg` = 下标）、
   `timer`、`pl011` 与它的 `apb-clk`、`interrupt-controller`（GICv3，GICR 大小按 vCPU 数）。不出 `hsm` 节点（VM2 不是
   Service VM）；virtio-mmio 节点等 DM-005 把设备挂到 VM2 时再加（窗口已在布局里）。
3. **写入器**：`devicemodel/arch/arm64/fdt.c`，版本 17（最低兼容 16）、只有终止项的保留表、属性名不去重；容量不够、RAM
   小于 DTB 末端或超出窗口、vCPU 数为 0 都返回 0，不写半个 DTB。
   ponytail：只写不读；需要读或改设备树（透传设备、用户给的 DTB 覆盖）时再评估 libfdt。
4. **入口与 `x0` 仍归 hypervisor 配置**：DM 不能设 vCPU 寄存器，所以 `vm_configs[2]` 的 `entry` / `bootinfo_ipa` 与 DM
   布局必须相等，由 `stage2_build_test`（链接 `vm_configs.c`、`CONFIG_NR_VMS=3`）守住。ponytail：有了 vCPU 寄存器 ioctl（ACRN `SET_VCPU_REGS`）后入口与 `x0` 归 DM，配置字段删掉。
5. **vCPU 数**：DM 布局写死 2（`vm_configs[2].vcpu_pcpu` 两项）。ponytail：VM 查询带出 vCPU 数，或 DM 的
   VM 配置（DM-003）接管时改成运行期值。
6. **验收**：
   - host：`guest_fdt_test` 查头部、边界与容量（差一个字节返回 0），并把 DTB 写出；`guest_fdt_compare.py` 用 `dtc` 把它与
     `qemu_virt.dts`（`HV_VM=2`，宿主 `cpp`）反编译，根属性与 psci、cpus、timer、pl011、apb-clk、interrupt-controller
     逐行相同（含 phandle、`interrupt-parent`、时钟），memory 与 chosen 等于给定参数，`hsm` 只在 DTS 一侧。`dtc` 缺失时沿用
     构建 guest DTB 的报错。布局对照见规则 4、5。
   - Linux gate：`--launch-test` 每轮把按实际 RAM 生成的 DTB 写到 DTB 地址；最小 guest 先 `ldr w2, [x0]`，存到 RAM 末尾
     前 16 字节，`dsb sy`（guest MMU 关闭，写是 Device 类型），再存魔数；DM 以 acquire 读到魔数后，把那个字与自己写下的
     DTB 前 4 字节比较。真正的“guest 读 memory 节点”在 DM-002/ARM
     Linux 进 shell 时证明（MemTotal ≈ 128 MB）。

## DM-005/ARM 修订（2026-12-02）

规则 2 的 virtio-mmio 节点已加：`guest_dt.virtio_slots` 是 DM 中断线表的位图（表的基线是 `GUEST_VIRTIO_GSI`，所以第 i 位
就是槽 i），每一位出一个 `virtio_mmio@<0x0B00_0000 + i × 0x200>` 节点，`interrupts = <0 (65 + i) 1>`、`dma-coherent`，
与 VM1 的 DTS 节点逐行相同（`guest_fdt_compare.py --virtio`）。gsi → SPI 的换算只在 arm64 的布局与 `fdt.c` 里。

## DM-014/ARM 修订（2026-12-03）

规则 2、3 改为：psci、cpus、timer 与 GIC 从 Service VM 自己的设备树（`/sys/firmware/fdt`）派生，其余宿主节点一律不进 guest
（白名单）。取来的只有 PSCI 的 `compatible`、第一个 CPU 的 `compatible`、timer 的 `compatible` / `interrupts` / `always-on`、
GIC 的节点名；PSCI 的 `method` 固定为 `hvc`（ADR-0017），vCPU 节点、GIC 的 `compatible` / `reg` / `phandle` 仍由布局生成。
宿主树先核对：GICv3、3 格中断、GICD / GICR 等于布局，不符就不建树、VM 不启动。`fdt.c` 加一个带边界检查的只读遍历器
（约 150 行），仍不引入 libfdt；规则 3 的 `ponytail:` 改为“要原地编辑设备树时再评估 libfdt”。不再有静态模板后备。
`guest_fdt_compare.py` 增加 `--host`，对 QEMU 原始 `virt` 树（`tests/host/qemu_virt_host.dts`）检查派生与裁剪。见
[DM-014/ARM spec](../superpowers/specs/2026-12-03-dm014-arm-guest-fdt-design.md)。

## 按板描述修订（2026-12-10）

hypervisor 的设备不再写进布局。DM 按下面的来源取：

- **vGIC、vuart**：从 Service VM 自己的树取。vGIC 取 GIC 节点的 `reg`。vuart 取根下 `arm,pl011` 节点的 `reg` 与 `interrupts`。
- **vWDT、vITS**：从 Service VM 的 `hyper,hsm` 节点取，属性是 `hyper,guest-watchdog = <addr(2) spi>` 和
  `hyper,guest-its = <addr(2)>`。Service VM 自己不能有这两个设备，所以与 ADR-0036 的 `hyper,peer-ram` 一样走 hsm 节点。
  没有这两个属性时，DM 不生成对应节点；没有 vITS 时，PCI 节点也不带 `msi-map`。

- **直通功能的 BAR 窗口**（2026-12-10 补充）：hsm 节点的可选属性 `hyper,guest-pci-mmio = <addr(2) size(2)>`，是主机的 BAR 窗口
  （GPA = HPA，必须在 4 GB 以下）。持有直通功能的 VM，PCI 节点的 `ranges` 用这个窗口。没有这个属性时用布局里的窗口：
  QEMU 上两者相同。RK3588 的窗口在 `0xf4200000`，见 [HV-292 spec](../superpowers/specs/2026-12-10-hv292-rk3588-pcie-pt.md) 的切片 2b。

“GICD / GICR 等于布局”的核对改为运行期冲突检查：从 host 取来的设备如果落进 RAM、RTC、virtio 槽或 PCI 窗口，
或者占用了 DM 的 INTx / virtio 中断线，就不建树；hsm 节点给出的 BAR 窗口也一样。

已知缺口“真机上 DM 写入代码与 DTB 后的缓存维护”已关闭。启动前，DM 对 guest 全部 RAM 执行 `dc civac` 到 PoC，
再对 Image 失效 I-cache。见 [spec](../superpowers/specs/2026-12-10-dm-board-devices.md)。

## 设计模式

- 选用：**Builder**——`begin / prop* / end` 分步构造、最后写 `FDT_END` 与头部，`guest_fdt_build` 是唯一的 Director。
- 放弃：Prototype 式“编一个模板 DTB 再改 memory 节点”（改 FDT 要读写两套代码，比生成还多）；按架构的 Strategy 表
  （AMD / Intel 走 e820 / ACPI，到 AMD-DM 批次再看共用点，现在只有一个实现）。

## Considered Options

- **DM 运行期生成（选中）**：DTB 跟着 DM 的 RAM 和设备走，与 ACRN 由 DM 描述 guest 硬件一致。代价：约 150 行写入器与
  一份需要对照 hypervisor 的布局表。
- **构建期 `HV_VM == 2` 的 DTB 放进 Service VM 的 rootfs**：最省代码；否决：memory 节点和设备节点与 DM 的运行期选择脱钩，
  DM 运行期决定的 RAM 大小、bootargs、initrd 与模拟设备都要回头改 DTS。
- **引入 libfdt**：功能最全；否决（当前）：工具链 sysroot 里没有，为只写的 150 行引入约 2000 行 vendored 代码不值。

## Consequences

- DM 开始持有一份 ARM guest 布局；它与 hypervisor 配置、与静态 VM 的 DTS 的一致性只由 host 测试保证，改 `board.h`、
  `vm_configs.c` 或 `qemu_virt.dts` 的人会在 `make host-test` 看到。
  2026-12-24 补：给静态 VM1 加 DM 设备还要把地址加进 `board.h` 的 `BOARD_VM1_FWD_WIN`，否则 VM1 访问它会拿到外部 abort；`stage2_build_test` 核对窗口与 DM 布局一致（[报告](../reports/2026-12-24-static-vm-forward-window.md)）。
- DM-002/ARM 只需按布局装 Image / initrd、调用 `guest_fdt_build`（带 bootargs 与 initrd 范围）。
- **已知缺口**：virtio-mmio 节点（DM-005）；vCPU 数写死；入口与 `x0` 由配置决定；真机上 DM 写入代码与 DTB 后的缓存维护
  （DM-002/ARM）。

## 分片与估计

单片，约 1 天：布局表、写入器、host 测试、launch 测试的 FDT 检查、文档。范围锁：Image / initrd 装载（DM-002/ARM）、
virtio 节点（DM-005）、vCPU 寄存器 ioctl 都不在本票。
