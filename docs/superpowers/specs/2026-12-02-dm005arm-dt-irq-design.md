# DM-005/ARM：DM 分到的中断线写进设备树，VM2 的 Linux 收到模拟设备的中断 —— 设计

> 2026-12-02。Linear [H-238](https://linear.app/jamestam/issue/H-238)（父票 DM-005 / H-134，批次 DM-Core 动态部分）。
> 前提：[DM-005/通用 spec](2026-12-02-dm005-irq-table-design.md)（中断线表，线即槽）、
> [ADR-0039](../../adr/0039-dm-builds-arm-guest-device-tree.md)（布局与运行期设备树）、
> [DM-002/ARM spec](2026-12-02-dm002arm-image-boot-design.md)（`--kernel` 启动 VM2）。关卡①评审 approve with changes（1 major、6 minor），已并入。

## 目标

DM 给 DM 拉起的 VM2 挂一个模拟设备（已有的 virtio-console），线从表里分（`irq_alloc`），DM 生成的设备树里出现
对应的 `virtio_mmio` 节点与 `interrupts`；VM2 的 Linux 绑定驱动、`/dev/hvc0` 回显、`/proc/interrupts` 里那条线计数 > 0。
票面验收写的是 “VM1”，本工程 DM 拉起的是 VM2（ADR-0038），按 VM2 验收。

## 决定

1. **gsi → GIC SPI 的映射只在 arm64**：设备树从表的位图出节点——表里第 i 位被占，就是槽 i：
   `virtio_mmio@<GUEST_VIRTIO_BASE + i × 0x200>`，`interrupts = <0 (GUEST_VIRTIO_SPI + i) 1>`（SPI、边沿上升，与 VM1 的 DTS
   相同），`dma-coherent`。`struct guest_dt` 加 `uint64_t virtio_slots`（位图），`guest_fdt_build` 按位序输出，放在 `pl011`
   之后、`apb-clk` 之前（与 DTS 的顺序一致；VM1 的 DTS 中间还有 `hsm`，比较时本就排除）。不另传设备列表：线与槽是同一
   资源（DM-005/通用 决定 1）。位图等于槽图**只因为表的基线是 `GUEST_VIRTIO_GSI`**：`launch_boot` 在填 `virtio_slots`
   前检查这一点，`guest_fdt_build` 拒绝 `GUEST_VIRTIO_SLOTS` 及以上的位。
2. **`--kernel` 可带 `--vcon`**：`main.c` 在启动前 `irq_alloc` 一条线、由线推出窗口
   `ipa = GUEST_VIRTIO_BASE + (gsi − GUEST_VIRTIO_GSI) × GUEST_VIRTIO_STRIDE`，`virtio_console_init(ctx, ipa, gsi)`；失败打印
   线号与错误（DM-005/通用 关卡②推迟的 minor）。`--test-dev`、`--hold` 仍只给静态 VM。
3. **有设备就服务 io_req**：`launch_boot` 在设备树建好、看过 `*stop` 之后、紧挨 `vm_run` 之前 `vm_attach_ioreq_client`
   （CREATED 的 VM 可以附着：`hc_io_req_page` / `hsm_io_req_start` 不看生命周期），启动后用已有的 `dm_run` 代替 `sleep` 循环；
   **附着之后每条错误路径都先撤消费者再销毁**（HSM 在消费者服务该 VM 时拒绝 DESTROY）：附着失败 → 不启动、直接销毁；
   `vm_run` 失败 → 撤消费者（此时不可能欠请求）再销毁；`dm_run` 出错返回 → 再试一次撤消费者，仍失败则销毁也会失败，
   打印 “left in place”。收到信号时 `dm_run` 先撤下消费者（欠着的请求先答完），再 `launch_stop` 暂停到静默、销毁
   （HSM 在消费者仍服务该 VM 时拒绝 DESTROY，所以顺序必须是先撤消费者）。撤下后 guest 再访问设备只会让 vCPU 停在
   BLOCKED_IO，暂停照样静默。没有设备时不附着（与 DM-002/ARM 相同）。
4. **VM2 的 initrd 带 virtio 模块**（`virtio / virtio_ring / virtio_mmio / virtio_console.ko`，与 VM0 根目录同一份），
   `init` 不自动加载，gate 在 VM2 里 `insmod`（与 VM1 的做法相同）。重建步骤补进 `linux-gate-rebuild` devlog。

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/arch/arm64/guest_layout.h`、`fdt.c` | `virtio_slots`；节点输出（决定 1） |
| `devicemodel/core/main.c` | `--kernel` 接受 `--vcon`；分线、推窗口、注册；结束后打印 `hvc0 tx/rx` 与 io_req 统计 |
| `devicemodel/core/launch.c`、`include/launch.h` | `launch_boot` 带 `struct dm_stats *`：有设备则附着并 `dm_run`（决定 3） |
| `tests/host/guest_fdt_test.c`、`guest_fdt_compare.py`、`Makefile` | 两个槽的 DTB；DM 的 `virtio_mmio@b000000` / `@b000200` 与 `HV_VM=1` 参考 DTS 的同名节点逐行相同（新参考 `guest-ref-vm1.dtb`）；`slot` 位超出槽数拒绝 |
| `tests/run_linux_xvm_test.py` | VM2 带 `--vcon` 启动；VM2 里加载模块、`virtio` 设备 `0x0003` 状态 1、hvc0 回显、`/proc/interrupts` 里 SPI 65 那行计数 > 0；DM 的 tx = rx = 回显长度，io_req 统计 DM 与 HSM 一致 |
| Linux gate 镜像 | VM2 initrd 加 virtio 模块；重新钉住 |

```mermaid
sequenceDiagram
    participant DM as DM（VM0）
    participant T as irq 表
    participant HV as hypervisor
    participant G as VM2 Linux
    DM->>T: irq_alloc → 97（槽 0）
    DM->>DM: virtio_console_init(0x0b000000, 97)
    DM->>DM: guest_fdt_build：virtio_mmio@b000000，SPI 65
    DM->>HV: attach io_req；start
    G->>HV: virtio-mmio 访问（未映射 → 转发）
    HV->>DM: io_req
    DM->>HV: SET_IRQLINE(2, 97, PULSE)
    HV->>G: vGIC SPI 65 → virtio0 中断
```

## 验收

- host：`guest_fdt_compare.py` 加第二种模式——只比 `virtio_mmio@*` 节点，对 `guest-ref-vm1.dtb`（`HV_VM=1`）逐行相同；无槽的
  树仍走 `HV_VM=2` 的整树比较；位图越界拒绝。
- Linux gate ×3：DM 的输出行与顺序固定为 `created`、`started`、`destroyed`（`launch_boot`），然后 `hvc0 tx N rx N`、
  `stopped, io_req H unhandled 0 hsm H`（`main.c`）；设备状态 `0x00000001` 在 `insmod virtio_console` **之前**读；
  `/proc/interrupts` 显示的是 INTID：匹配 `GICv3\s+97\s+Edge\s+virtio0`，两列 CPU 计数之和 > 0。VM2 这一步期间不驱动 VM1 的
  hvc0（单消费者在 VM2 的 DM 手里）。之后 launch test 照旧（槽位复用）。`make test` 不受影响（只改 DM）。

## 设计模式

无新模式：设备树仍是 ADR-0039 的 Builder，节点来源是已有的中断线表。放弃“设备描述列表 + 遍历”（Iterator 形态的设备注册表）：
线即槽，位图已足够；有了第二种设备类型（blk / net 需要不同 compatible 以外的属性）再引入。

## 已知缺口

- 只有 virtio-console 一种设备可挂 VM2；多消费者（VM1 与 VM2 同时有 DM）仍不支持（单消费者）。
- 停止对忙碌的 guest 没有上界：每次撤消费者遇到欠请求要等约 1 s，`dm_run` 每轮只答一个；持续 virtio I/O 的 guest 可能让 DM
  长时间停不下来（gate 的 guest 空闲）。
- DM 被 SIGKILL 后（H-245：消费者仍在、无 DM），VM2 销毁不了，下一次 `--kernel` 在 `vm_create` 失败。恢复：`hyper-dm --vmid 2`
  接管消费者、SIGTERM 它，再用 `hsm_test` 暂停并销毁。DM-003 的生命周期驱动接管这件事。
- ponytail：节点只按位图生成，假设每个槽都是 virtio-mmio；出现非 virtio 设备时改成设备描述表。

## 时间盒

1 天。
