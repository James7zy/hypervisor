# XL-003/ARM：设备窗口按 VM 授权

> 2026-12-01。设计见 [spec](../superpowers/specs/2026-12-01-xl003-arm-device-windows-design.md)，
> 结果见[切片报告](../reports/2026-12-01-xl003-arm-device-windows.md)。

## 做了什么

- `struct vm_config` 新增 `dev_win[VM_MAX_DEV_WIN]`（`base`、`size`；`size = 0` 为空位）。
- `stage2_build()` 不再恒等映射整段 0–1 GiB 设备区，只映射每个 VM 自己的授权窗口
  （Device-nGnRE、RW、XN，4 KB 粒度）。
- `dev_config_valid()`：窗口必须 4 KB 对齐、在设备区内、不碰 GIC 与 PL011 的 2 MB 陷入窗口；
  否则整个 build 失败，不装任何映射。`stage2_build_check()` 要求设备叶子都在窗口内。
- survivor profile（`svm_xvm2`）给 VM0、VM1 各一页 virtio-mmio；Linux profile 没有窗口。

## 为什么这样做

- 旧布局让任一 guest 都能直接驱动任一物理设备，包括别的 VM 正在用的。
- 今天没有 guest 需要恒等设备区：Linux DTB 只有 GIC、PL011（都陷入模拟）和 timer。
- 未授权访问复用已有路径：Service VM 走 `s2 fault` park，用户 VM 走 HV-023b 转发给 DM，
  两种情况都到不了设备。

## 用法

给 VM 授权一个设备（例如 HV-027 的直通设备），在 `vm_configs.c` 对应条目里写：

```c
.dev_win = { { BOARD_XXX_BASE, 0x1000 } },
```

DTB 里同时描述该设备；地址必须是 4 KB 对齐的物理设备地址（恒等映射）。
