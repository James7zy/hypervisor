# DM-002/ARM：DM 装载 ARM64 Image、initrd 与设备树并启动 —— 设计

> 2026-12-02。Linear [H-240](https://linear.app/jamestam/issue/H-240)（父票 DM-002 / H-121，批次 DM-Core 动态部分）。
> 关卡①评审 approve with changes，已并入（见切片报告）。前提：[ADR-0038](../../adr/0038-dm-launched-vm-ram-from-service-vm.md)（DM 提供 RAM）、
> [ADR-0039](../../adr/0039-dm-builds-arm-guest-device-tree.md)（布局与设备树）。批次出口：DM 运行期创建的 VM2 进入 shell。

## 目标

DM 把 ARM64 Linux `Image`、可选 initrd 装进 VM2 的 RAM，生成带 bootargs 与 initrd 范围的设备树，按 arm64 启动约定启动；
VM2 的 Linux 进入 shell，看到 DM 给的 128 MB 与 2 个 CPU。

## 决定

1. **入口按启动约定放在 2 MB 对齐处**：`Documentation/arm64/booting.rst` 要求 Image 放在“2 MB 对齐的基址 + `text_offset`”。
   今天的 Linux（5.8 起）`text_offset` 为 0、flags bit 3 = 1（可放任意位置）。静态 VM 沿用的 `0x4008_0000` 不是 2 MB 对齐
   （能跑是因为内核自己重定位），DM 拉起的 VM 不沿用：`vm_configs[2].entry` 与 DM 的 `GUEST_KERNEL_IPA` 改为
   `0x4000_0000`（RAM 起点，2 MB 对齐）。ADR-0039 规则 1 的 Image 行随之修订。
   - DM 只能接受 `text_offset == GUEST_KERNEL_IPA − 2 MB 对齐基址 == 0` 的 Image（入口由配置定，DM 不能设 PC）。
     ponytail：有了 vCPU 寄存器 ioctl 后入口跟着 `text_offset` 走（ADR-0039 规则 4 的触发条件）。
2. **Image 头校验**（信任边界之内——文件由 Service VM 的 root 给，但校验便宜且防止把错文件当内核）：
   magic `ARM\x64`（偏移 56）、小端（flags bit 0 = 0）、`image_size != 0`（0 是 3.17 之前的内核，`text_offset` 不可信）、
   `text_offset == 0`；有效大小 `max(文件长度, image_size)` 必须在 DTB 之前结束（`< 0x200_0000`）。
   initrd 放 `GUEST_INITRD_IPA`，长度不超过 RAM 末尾。纯函数 `image_check()` 可 host 测试。
3. **x0..x3 与 PSTATE**：hypervisor 的 `vcpu_arch_reset` 已按约定设置（`x0` = `bootinfo_ipa` = DTB，`x1..x3` = 0，EL1h、
   DAIF 全屏蔽、MMU 关）；本票不改。
4. **DM 用法**（ACRN `acrn-dm` 同名选项）：`hyper-dm --vmid 2 --kernel <Image> [--ramdisk <initrd>] [--bootargs <s>]`：
   创建、`vm_setup_memory`、装载、`guest_fdt_build`、`vm_run`，打印 `dm: vmN started`；收到 SIGINT / SIGTERM 后暂停到静默、
   销毁，打印 `dm: vmN destroyed`。不挂 io_req 消费者（VM2 没有 DM 设备；DM-005 再挂）。生命周期策略（guest 自己关机、
   重启）归 DM-003：本票只有“信号 → 销毁”。
5. **`guest_insn_fetch` 接受 DM 提供的 RAM**（ADR-0038 记下的缺口）：post-launched VM 的 PA 是 Service VM 分区里的页。
   AT S12E1R 已经走过 VM2 自己的 Stage-2，所以 PA 必是 VM2 被映射的页；EL2 只需确认它在 EL2 读得到的范围内：
   post-launched 时把窗口换成 Service VM（`vm_configs[0]`）的 `[ram_pa, ram_pa + mem_size)`。这个窗口与 `HC_VM_MEM_REGION` MAP 的来源边界相同（MAP 只接受 Service VM 自己的 RAM，`hypercall.c`；VM0 是
   Service VM，`vm_is_service`），两处检查要一起改。
6. **代码位置**：Image 装载放进已有的 `devicemodel/core/launch.c`（它已经是“拉起 post-launched VM”的地方：创建、给内存、
   暂停静默、销毁），`launch_test` 与新的 `launch_boot` 共用这些步骤；`image_check` 声明在 `launch.h`。
   ponytail：x86 的 bzImage / zero page 到 AMD-DM 批次再拆 `arch/`。

## 改动

| 位置 | 内容 |
|---|---|
| `hypervisor/arch/arm64/vmexit/data_abort.c` | 决定 5 |
| `hypervisor/common/vm/vm_configs.c`、`devicemodel/arch/arm64/guest_layout.h` | 决定 1：`[2]` 的入口与 `GUEST_KERNEL_IPA` = `0x4000_0000` |
| `devicemodel/core/launch.c`、`include/launch.h`、`core/main.c` | 决定 2、4、6；最小 guest 先做一次 ISV=0 的 vuart 读（`ldr w3, [x4], #4`，x4 = UARTIFLS）以覆盖决定 5 |
| `tests/host/vmmapi_test.c` | `image_check` 的边界；最小 guest 新指令逐字对照 GNU as |
| `tests/run_linux_xvm_test.py` | DM 拉起 VM2 的 Linux：等 VM2 的 shell 横幅再聚焦（H-249），`/proc/cmdline` 有 `hv.vm=2`，MemTotal 在 100–128 MB，CPU `0-1`；回 VM0 结束 DM；之后的两轮 launch test 证明真实 guest 销毁后槽位可复用（定时器等残留） |
| Linux gate 镜像（构建产物，`tests/linux-gate.sha256` 钉住） | VM0 的 initramfs 加 `/vm2/Image`（同一个 Image）与 `/vm2/initrd.cpio.gz`（不含 HSM / DM / virtio 模块的同一 busybox rootfs）；重建步骤写进 `docs/devlog/2026-11-06-linux-gate-rebuild.md` |

```mermaid
sequenceDiagram
    participant DM as DM（VM0）
    participant H as HSM
    participant HV as hypervisor
    participant G as VM2
    DM->>H: VM_CREATE(2)；SET_MEMSEG 128 MB
    DM->>DM: image_check；Image → 0x4000_0000；initrd → 0x4400_0000
    DM->>DM: guest_fdt_build(bootargs, initrd) → 0x4200_0000
    DM->>H: VM_START(2)
    HV->>G: PC = 0x4000_0000，x0 = 0x4200_0000
    G->>G: Linux 启动，vm2:~ #
    Note over DM: SIGTERM
    DM->>H: PAUSE → 静默 → VM_DESTROY（HSM 解除固定）
```

## 验收

- host：`image_check`（magic、大端、`image_size == 0`、`text_offset != 0`、刚好放下 / 多一字节越过 DTB、文件比头短）；
  最小 guest 的指令序列。
- Linux gate（×3）：上表的 VM2 步骤；launch test 两轮仍通过（覆盖 ISV=0 取指）；`make test`（hypervisor 改了
  `data_abort.c` 与 `vm_configs.c`）。
- 变异：去掉决定 5 → launch test 的魔数等不到（vCPU 停在取指失败）。

## 已知缺口

- 静态 VM 的入口仍是 `0x4008_0000`（能跑，但不合启动约定的字面要求；改它要动 QEMU 装载地址与 board.h，不在本票）。
- guest 自己关机 / 重启（lifeline）的处理归 DM-003；真机缓存维护；VM2 没有 virtio 设备（DM-005）。

## 时间盒

1.5 天。到期未完成的部分记为已知缺口。
