# DM-004/ARM：ARM guest 的 IPA 布局与运行期设备树 —— 设计

> 2026-12-02。Linear [H-241](https://linear.app/jamestam/issue/H-241)（父票 DM-004 / H-126，批次 DM-Core 动态部分）。
> 决定见 [ADR-0039](../../adr/0039-dm-builds-arm-guest-device-tree.md)（关卡①评审 approve with changes，已并入）。

## 目标

DM 创建的 ARM guest（VM2）使用与 hypervisor 一致的 IPA 布局，并拿到一份由 DM 按实际 RAM 生成的设备树。

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/arch/arm64/guest_layout.h` | 布局常量（ADR-0039 规则 1）与 `guest_fdt_build()` 声明 |
| `devicemodel/arch/arm64/fdt.c` | FDT 写入器与 `guest_fdt_build()`（规则 2、3） |
| `devicemodel/core/launch.c`、`main.c` | 用布局常量代替字面量；每轮写 DTB；最小 guest 读 `[x0]` 回报；DM 检查 FDT 魔数 |
| `Makefile` | DM 与 host 测试加 `fdt.c`、`-Idevicemodel/arch/arm64` |
| `tests/host/guest_fdt_test.c`、`guest_fdt_compare.py`（新） | 头部与边界；`dtc` 反编译后与 `qemu_virt.dts`（`HV_VM=2`）逐节点比较 |
| `tests/host/stage2_build_test.c` | 布局对照 `vm_configs[2]`、`VCPUS_PER_VM`、`board.h` |
| `tests/host/vmmapi_test.c` | 最小 guest 的新指令序列与 GNU as 逐字比较 |
| `tests/run_linux_xvm_test.py` | 每轮期望 “found our N-byte device tree at x0 = 0x42000000” |
| `hypervisor/common/vm/vm_configs.c` | `[2]` 的 ponytail 注释指向 DM 布局与对照测试 |

```mermaid
sequenceDiagram
    participant DM as DM（--launch-test）
    participant HV as hypervisor
    participant G as VM2 最小 guest
    DM->>DM: vm_create + vm_setup_memory（128 MB）
    DM->>DM: guest_fdt_build(ram_size) → RAM + 0x200_0000
    DM->>DM: 入口写最小 guest
    DM->>HV: vm_run
    HV->>G: PC = entry，x0 = bootinfo_ipa（vm_configs[2]）
    G->>G: ldr w2,[x0]；str w2,[end-16]；dsb sy；str magic,[end-8]
    DM->>DM: 看到 magic，再读 end-16 == FDT 魔数
    DM->>HV: pause、destroy
```

## 验收

- host：`guest_fdt_test`（头部、容量差一字节返回 0、RAM / vCPU / initrd 边界）；`guest_fdt_compare.py`（与 `HV_VM=2` 的
  DTS 共有的 6 个节点和根属性逐行相同，memory 与 chosen 等于给定参数）；`stage2_build_test`（布局 = `vm_configs[2]`、
  `VCPUS_PER_VM`、`board.h`）；`vmmapi_test` 的新指令序列与 GNU as 逐字相同。两处各种一个变异（删 `interrupt-parent`、
  改 `vm_configs[2]` 的窗口）都被抓到。
- Linux gate：两轮 launch test 都打印 DTB 被 guest 看到，`--launch-test` 仍 “passed twice”。
- `make test` 不受影响（DM 与 HSM 之外无改动；`vm_configs.c` 只改注释）。

## 时间盒

1 天（与 DM-004/通用 片 A 同量级）。到期未完成的部分记为已知缺口。
