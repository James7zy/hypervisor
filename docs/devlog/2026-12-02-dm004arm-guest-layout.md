# DM-004/ARM：ARM guest 的 IPA 布局与 DM 生成的设备树

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-dm004arm-guest-layout.md)，设计见
> [spec](../superpowers/specs/2026-12-02-dm004arm-guest-layout-design.md)，决定见 [ADR-0039](../adr/0039-dm-builds-arm-guest-device-tree.md)。

## 做了什么

- `devicemodel/arch/arm64/guest_layout.h`：DM 拉起的 ARM guest 的布局（GIC、PL011、virtio 槽、RAM、Image、DTB、initrd）。
- `devicemodel/arch/arm64/fdt.c`：只写的 FDT Builder 与 `guest_fdt_build()`，节点与 `guest/qemu_virt.dts` 给 VM1 的同构，
  memory 节点是 DM 给的 RAM。
- `--launch-test` 每轮把 DTB 写到 `0x4200_0000`；最小 guest 读 `[x0]` 回报，DM 核对它是自己写下的 DTB。

## 怎么用

```c
struct guest_dt dt = {
    .ram_size = ctx.ram_size, .nr_vcpus = GUEST_NR_VCPUS,
    .bootargs = "console=ttyAMA0 hv.vm=2",
    .initrd_start = GUEST_INITRD_IPA, .initrd_end = GUEST_INITRD_IPA + initrd_len,
};
size_t n = guest_fdt_build((uint8_t *)ctx.ram + (GUEST_DTB_IPA - ctx.ram_gpa), GUEST_DTB_MAX, &dt);
if (n == 0)
    /* 放不下、RAM 太小或超出窗口：不要启动 */;
```

```mermaid
classDiagram
    class guest_layout_h {
        GUEST_RAM_BASE / GUEST_RAM_MAX
        GUEST_KERNEL_IPA / GUEST_DTB_IPA / GUEST_INITRD_IPA
        GUEST_GICD_BASE / GUEST_GICR_BASE / GUEST_UART_BASE
        GUEST_NR_VCPUS
    }
    class fdt_c {
        guest_fdt_build(buf, cap, dt) size_t
        -begin() / prop() / end()
    }
    class vm_configs_2 {
        entry
        bootinfo_ipa
        mem_base / mem_size
    }
    fdt_c ..> guest_layout_h
    vm_configs_2 .. guest_layout_h : stage2_build_test 对照
    fdt_c .. qemu_virt_dts : guest_fdt_compare.py 对照
```

## 怎么排查

- `make host-test` 里 `guest_fdt_compare` 报 “node X differs”：改了 `guest/qemu_virt.dts` 的共有节点（或 `fdt.c`），两边要一起改；
  只给静态 VM 的节点用 `#if HV_VM` 包起来，或加进脚本的 `REF_ONLY`。
- `stage2_build_test` 在布局断言上失败：改了 `vm_configs[2]` 或 `board.h`，DM 的 `guest_layout.h` 要跟着改。
- gate 里 “x0 does not point at our device tree”：hypervisor 交给 guest 的 `x0`（`bootinfo_ipa`）与 DM 放 DTB 的地址不一致。
- 想看 DM 出的树：`build/host/guest-dm.dtb`，`dtc -I dtb -O dts build/host/guest-dm.dtb`。
