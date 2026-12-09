# ARM 固件保留内存（carveout）不进任何 VM 的 Stage-2

> 2026-12-09。结果见[切片报告](../reports/2026-12-09-arm-fw-carveout.md)，设计见
> [spec](../superpowers/specs/2026-12-09-arm-fw-carveout.md)。来源：路线图 HV-014（Jira HV-131）。

## 做了什么

- 板级 `board.h` 新增 `BOARD_FW_CARVEOUT`：固件自留的物理区间列表（`{ base, size }`，size 0 表示没有）。
- `mmu/fw_carveout.h` 的 `fw_carveout_hit(pa, len)` 判断一段物理地址是否碰到它。
- 建表（`stage2_build`）与自检（`stage2_build_check`）拒绝：静态 VM 的 RAM、任何设备窗口（GPA = HPA）、Service VM 的 peer 窗口
  指向的 peer RAM。被拒的 VM 留在 OFF。
- 运行时 `stage2_region_op(MAP)` 兜底拒绝碰到 carveout 的页。

## 怎么用

移植新板时，把主机 DT `/reserved-memory` 里的 no-map 区（TF-A BL31、OP-TEE 等）抄进 `BOARD_FW_CARVEOUT`：

```c
#define BOARD_FW_CARVEOUT { { 0x00000000UL, 0x00200000UL }, \
                            { 0x08400000UL, 0x01000000UL } }
```

（数值只是格式示例，以板子 DT 为准。）qemu_virt 没有 EL3 固件，列表为 `{ { 0, 0 } }`。回归：`make test-qemu-carveout`。

## 怎么排查

- 启动日志 `[hv] stage2: VMID <n> maps firmware-reserved memory` 后跟 `VM<i> arch init failed; VM left OFF`：
  该 VM 的 RAM 或设备窗口落在 carveout 里，改 `vm_configs.c` 或板级列表。Service VM 也被拒时，看它的 `peer_ram_vm`。
- 运行时 `[hv] stage2: VM<i> map of firmware memory 0x... refused`：有映射入口拿到了 carveout 的物理地址
  （板级 `BOARD_PT_MMIO_DEVS` 写错，或新加的映射路径），对应 hypercall 回 EINVAL / EBUSY。

## 为什么这样做

- hypervisor 不读主机 DT，内存布局全在板级静态配置里；carveout 与 `BOARD_HYP_MMIO` 一样是板级黑名单。
- VM 的映射只有建表和 `stage2_region_op` 两个入口，SMMU 跟随 Stage-2，两处都查就覆盖全部路径。
- peer 窗口单独查：peer VM 被拒后，Service VM 的 peer 窗口仍会把它的 RAM 映进来。

## 已知缺口

运行时兜底没有测试覆盖；启动镜像复制在建表前读写 VM 的 RAM，不查 carveout；真机（TZASC、BL31）未验证。见切片报告。
