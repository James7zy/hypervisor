# XL-003/通用：VM 配置拆成通用核心与 `vm_config_arch`

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-xl003-common-config-split.md)，设计见
> [spec](../superpowers/specs/2026-12-02-xl003-common-config-split-design.md)。

## 做了什么

- `struct vm_config` 去掉 `vmid`、`bootinfo_ipa`，内嵌 `struct vm_config_arch arch`（`<arch/vm_config.h>`）。
- arm64：`{ u16 vmid; uintptr_t bootinfo_ipa; }`；x86 桩：同名占位，AMD-Core 时换成 ASID 与启动参数页。
- 启动行（`SVM: launching VMID=…` / `[hv] Linux guest: VMID=…`）从通用 `vm_init` 挪到 arm64 `vcpu_arch_reset`。

## 怎么写一个 VM 配置

```c
[1] = { .entry = …, .mem_base = …, .ram_pa = …, .mem_size = …,
        .arch.vmid = 2, .arch.bootinfo_ipa = BOARD_LINUX_DTB_IPA,
        .vcpu_pcpu = {0, 1}, VM_VUART_CONFIG },
```

```mermaid
flowchart LR
    C["vm_config（通用）"] -->|"entry / RAM / 亲和 / 窗口 / 中断线"| COMMON["vm.c、stage2_build（检查）、hypercall"]
    C -->|".arch"| ARCH["arm64：stage2.c（VTTBR）、guest/vm.c（x0、启动行）"]
```

## 为什么这样做

- 沿用 `struct vcpu_arch` / `<arch/vm.h>` 的内嵌接缝，不加钩子；VMID 的运行期分配留给 HV-045。
- 桩用同名字段：`vm_configs.c` 两个架构共用，且 arm64 的 `stage2_build` host 测试编译时用的是 x86 桩的头
  （桩头注释写明了这个依赖）。
