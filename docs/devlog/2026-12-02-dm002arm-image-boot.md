# DM-002/ARM：DM 装载 ARM64 Image 并启动 VM2 的 Linux

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-dm002arm-image-boot.md)，设计见
> [spec](../superpowers/specs/2026-12-02-dm002arm-image-boot-design.md)；前提 [ADR-0038](../adr/0038-dm-launched-vm-ram-from-service-vm.md)、
> [ADR-0039](../adr/0039-dm-builds-arm-guest-device-tree.md)。

## 做了什么

- DM `--kernel IMAGE [--ramdisk FILE] [--bootargs ARGS]`（ACRN `acrn-dm` 同名）：创建 VM2、给 128 MB、按
  `booting.rst` 校验 Image 头并装到 `0x4000_0000`、initrd 装到 `0x4400_0000`、生成带 bootargs 与 initrd 范围的设备树、启动；
  收到 SIGINT / SIGTERM 后暂停到静默并销毁。
- VM2 的入口改为 RAM 起点（2 MB 对齐，`text_offset` 0）；DM 的布局同步。
- hypervisor：post-launched VM 的 ISV=0 取指接受 Service VM 分区里的 PA（ADR-0038 记下的缺口）。最小 guest 先做一次
  ISV=0 的 vuart 读来覆盖它。

## 怎么用

在 Service VM 里：

```sh
/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz \
    --bootargs 'earlycon=pl011,0x9000000 console=ttyAMA0 nokaslr hv.vm=2' &
# Ctrl-T，vm_console 2：VM2 的 shell（vm2:~ #）
# Ctrl-T，vm_console 0，然后：
kill %1        # DM 暂停 VM2、销毁它，HSM 把 128 MB 还给 VM0
```

```mermaid
sequenceDiagram
    participant U as VM0 shell
    participant DM as hyper-dm
    participant HV as hypervisor
    participant G as VM2 Linux
    U->>DM: --kernel / --ramdisk / --bootargs
    DM->>HV: create，SET_MEMSEG，装载 Image / initrd / DTB，start
    HV->>G: PC = 0x4000_0000，x0 = 0x4200_0000
    G-->>U: （控制台）vm2 interactive shell
    U->>DM: SIGTERM
    DM->>HV: pause → 静默 → destroy
```

## 怎么排查

- `dm: vm2 kernel ...: Invalid argument`：不是 arm64 Image、大端、`image_size` 为 0（3.17 之前），或 `text_offset` 不是 0
  （入口由 `vm_configs[2]` 固定，DM 不能改 PC）。`File too large`：Image（含 bss）会盖到 `0x4200_0000` 的 DTB。
- VM2 没有输出：先看 `[hv]` 的 launch 行与 `vm_list`（应为 `2 2-3 on`）；再看 DM 是否打印了 `started`。
- vCPU 停在 MMIO 上、没有 `s2 fault` 以外的日志：ISV=0 取指失败——检查 `guest_insn_fetch` 的窗口（post-launched 用
  `vm_configs[0]` 的分区）。
- 不要在 VM2 打印 shell 横幅之前把焦点切过去打字（H-249）：没人读的 vuart 会塞满。
