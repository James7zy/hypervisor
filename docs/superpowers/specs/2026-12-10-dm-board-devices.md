# DM 按板描述 guest 设备 + 装载后的缓存维护（RK3588 上跑 VM2）

> 2026-12-10。路线图 XL-007（Jira HV-89）剩余项“VM2 上板”。修订 [ADR-0039](../../adr/0039-dm-builds-arm-guest-device-tree.md)
> 的“布局表”一节，并关闭它记下的已知缺口“真机上 DM 写入代码与 DTB 后的缓存维护”。
> **时间盒**：1 个工作日（2026-12-10 至 2026-12-11）。到期即止，未完成部分记为已知缺口。

## 问题

上一片在板上跑起了 VM0、VM1，VM2（DM 拉起）停在 halted。原因有两个：

1. DM 生成 guest 设备树时，hypervisor 提供的 4 个设备（vGIC、vuart、vWDT、vITS）用的是 `guest_layout.h` 里的 QEMU 地址；
   `host_find` 还要求 Service VM 树里的 GIC 必须在 `0x08000000`，否则拒绝。板上的 vGIC 在 `0xfe600000`，vuart 在 `0xfeb50000`，
   没有 vWDT，DM 直接失败。
2. DM 用普通的可缓存匿名内存装 Image、initrd、DTB，VM2 以 MMU 关闭的状态启动、按非缓存方式读取。QEMU 不模拟缓存，
   所以没出问题；Cortex-A76 没有 FEAT_S2FWB，真机上 VM2 会读到旧数据。代码里有两处 `ponytail:` 注释记着这个缺口。

## 决定

- **D1 vGIC 与 vuart 取自 Service VM 自己的树**：hypervisor 给每个 VM 的 vGIC、vuart 地址相同（`BOARD_GIC_*`、
  `VM_VUART_CONFIG`），Service VM 的树就是它们的权威描述。DM 读取其 GIC 节点的 `reg`（GICD 基址与大小、GICR 基址），
  以及根下 `arm,pl011` 节点的 `reg` 与 `interrupts`。guest 的 GICR 大小仍按 vCPU 数计算（每个 0x20000，属于架构定义）。
- **D2 vWDT 与 vITS 由 hsm 节点的属性告知**：Service VM 自己不能有这两个设备节点（它的复位就是整机复位；vITS 只给 PCI 总线用），
  所以沿用 `hyper,peer-ram`（ADR-0036）的做法，在 Service VM 的 `hyper,hsm` 节点上加两个可选属性：
  - `hyper,guest-watchdog = <addr_hi addr_lo spi>`：hypervisor 给 guest 的 SP805；
  - `hyper,guest-its = <addr_hi addr_lo>`：hypervisor 的 vITS。

  没有这些属性，就不生成对应节点；没有 vITS 时 PCI 节点也不带 `msi-map`，只走 INTx。`qemu_virt.dts` 的 VM0 加上这两个属性，
  值等于 `BOARD_VWDT_*`、`BOARD_GIC_ITS_BASE`；`rk3588.dts` 两个都不加（板上没有 vWDT，vITS 未上板验证）。
- **D3 DM 自己的设备地址不变**：RTC、virtio 槽、PCI ECAM/MMIO 仍按 `guest_layout.h` 放在 `0x40000000` 以下。原先保证它们
  不与 vuart/vWDT 重叠的 `_Static_assert` 改成运行期检查：从 host 读到的任何一段与这些窗口重叠，`guest_fdt_build` 就返回 0。
- **D4 装载后清缓存**：`guest_load` 和 `launch_test` 写完之后，按 `CTR_EL0.DminLine` 对 guest 的**全部 RAM** 逐行执行
  `dc civac`（Linux 置了 `SCTLR_EL1.UCI`，EL0 可以执行），然后 `dsb sy`；再用 `__builtin___clear_cache` 对 Image 失效 I-cache。
  清整块 RAM 而不只是 Image、initrd、DTB：一是把本侧残留的脏行（包括上一次启动留下的）都写回，避免它们以后被逐出时
  覆盖 guest 在 MMU 关闭期间写入的数据；二是 invalidate 能保证轮询读到内存里的值。
  `launch_test` 轮询 guest 写回的那一行之前先 `dc civac`。只在 `__aarch64__` 下编译，host 测试（x86）走空实现。

**设计模式**：不新增结构。D1/D2 延续 ADR-0039 的“从 host 树取”（psci、cpus、timer、GIC 已是这样），D2 延续 ADR-0036
用 hsm 节点属性传递 hypervisor 事实的约定。放弃的方案：

- 按板编译期布局：要么一个板一个 DM 二进制，要么 initramfs 里放两份，与门禁镜像只钉一份冲突。
- 用 GIC 地址猜是哪块板：属于隐式耦合。

## 验收

1. `make host-test`：
   - `guest_fdt_test` 增加以 `rk3588.dts`（HV_VM=0）为 host 的用例：GIC 在 `0xfe600000`、`pl011@feb50000` 用 SPI 333，
     没有 watchdog、its、`msi-map`；
   - host 的 vuart 落进 RTC 页时，`guest_fdt_build` 拒绝；
   - `guest_fdt_compare.py` 三种模式都通过。
2. `make test`、`make test-linux` 全过（QEMU 上 VM2 的节点列表不变：仍有 `watchdog@90c0000`、its）。
   initramfs 按换镜像流程换入新的 `hyper-dm`。
3. 上板：VM0 里用 DM 拉起 VM2，VM2 进 shell，`/proc/cpuinfo` 显示 2 个 CPU；EL2 `vm_list` 显示 VM2 on。

## 范围锁

不做：板上 vITS/MSI、板上 vWDT、PCI 直通（白名单见 [rk3588-hardware-inventory.md](../../reference/arm/rk3588-hardware-inventory.md)）、
virtio 设备上板（只要求 VM2 进 shell，`--vcon` 等选项不在验收内）、big.LITTLE 的 CPU compatible。

```mermaid
sequenceDiagram
    participant DM as "DM（VM0 用户态）"
    participant FDT as "/sys/firmware/fdt（VM0 的树）"
    participant HV as "hypervisor"
    participant G as "VM2"
    DM->>FDT: GIC reg、pl011 reg/interrupts、hsm 的 guest-watchdog / guest-its
    DM->>DM: 装 Image、initrd，生成 DTB，检查与自有窗口不重叠
    DM->>DM: 全部 RAM dc civac 到 PoC，Image 的 I-cache 失效
    DM->>HV: START
    HV->>G: 进入 Image（MMU 关），读到的是内存里的新数据
```
