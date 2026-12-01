# XL-003/通用：VM 配置拆成通用核心与 `vm_config_arch`

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-02。归属
> [H-219](https://linear.app/jamestam/issue/H-219)（父票 XL-003 / H-124），批次 HV-Dynamic-VM。

## 问题

`struct vm_config` 里混着两类字段：三家共用的（RAM 区间与后备、入口、vCPU 亲和、设备窗口、虚拟中断号、
对端 RAM 窗口）和只对某个架构有意义的——`vmid`（arm64 的 Stage-2 VMID；AMD 是 ASID、Intel 是 VPID，HV-045 起
由 arch 分配）与 `bootinfo_ipa`（arm64 启动协议里 x0 指向的设备树；x86 是 zero page / e820）。通用代码
（`vm_init` 的启动日志）直接读这两个字段。

## 设计（本片）

- `include/vm_config.h` 去掉 `vmid`、`bootinfo_ipa`，加 `struct vm_config_arch arch;`，由新的
  `<arch/vm_config.h>` 定义（与 `<arch/vm.h>` 同样的接缝）：
  - arm64：`{ u16 vmid; uintptr_t bootinfo_ipa; }`。
  - x86 桩：同名两个字段，注释写明 AMD 的 ASID / 启动参数页在 AMD-Core 时换成自己的形状（桩只为链接检查）。
- 读这两个字段的地方都在 arch 里：Stage-2 的 VTTBR（`stage2.c`）、对端窗口的身份判断（`stage2_build.c`）、
  启动寄存器（arm64 `vcpu_arch_reset`）。通用 `vm_init` 里的启动日志移到 arm64 `vcpu_arch_reset` 末尾，文字不变
  （SVM 场景的期望文件按前缀匹配 `SVM: launching VMID=`）；`vcpu_arch_reset` 只在 `vm_init` 里对 vCPU0 调一次，
  输出顺序不变。
- `vm_configs.c`（唯一可读 `BOARD_*` 的通用文件，ADR-0015）用 `.arch.vmid` / `.arch.bootinfo_ipa` 指定初始化填两字段。
- VMID 的运行期分配与回收归 HV-045（本片只是把静态值挪进 arch 部分）。
- 选用模式：沿用 `struct vcpu_arch` / `<arch/vm.h>` 的“通用结构内嵌 arch 结构”接缝，不加钩子、不加间接层。

```mermaid
classDiagram
    class vm_config {
        entry
        mem_base / ram_pa / mem_size
        vcpu_pcpu[]
        vuart_base / vuart_irq / upcall_irq
        dev_win[]
        peer_ram_vm / peer_ram_ipa
        vm_config_arch arch
    }
    class vm_config_arch_arm64 {
        u16 vmid
        uintptr_t bootinfo_ipa
    }
    vm_config *-- vm_config_arch_arm64 : arm64
```

## 不做

- VMID / ASID 分配（HV-045/通用）；x86 的 e820、MMIO hole（AMD-Core）；把 `vm_configs.c` 挪进板级目录。
- vuart 的 PL011 地址仍在通用部分：vuart 在 `dm/`，是另一张票的事（DM-011）。

## 验收

- `make test-x86-stub` 编过；arch 边界检查通过；`make host-test`、`make test`（SVM 期望行不变）、
  `make test-linux`（3 次）全绿。
