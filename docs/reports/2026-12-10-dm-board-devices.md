# 切片报告：RK3588 上由 DM 拉起 VM2（DM 按板描述 guest 设备 + 装载后的缓存维护）

> 2026-12-10。来源：路线图 XL-007（Jira HV-89）剩余项“VM2 上板”。设计见 [spec](../superpowers/specs/2026-12-10-dm-board-devices.md)，
> 并修订了 [ADR-0039](../adr/0039-dm-builds-arm-guest-device-tree.md)。

## 改动

| 文件 | 内容 |
|---|---|
| `devicemodel/arch/arm64/fdt.c` | vGIC、vuart 从 Service VM 的树取（跳过 `status` 不是 okay 的 PL011）；vWDT、vITS 从 hsm 节点的 `hyper,guest-watchdog` / `hyper,guest-its` 取，缺省就不生成；新增冲突检查（落进 DM 自己的窗口、占用 DM 的中断线，或大小为 0、越过 2^64，都拒绝） |
| `devicemodel/arch/arm64/guest_layout.h` | 删掉 8 个板级常量，相关 `_Static_assert` 改为运行期检查 |
| `devicemodel/arch/arm64/launch.c` | 启动前对 guest 全部 RAM 执行 `dc civac` 到 PoC，再对 Image 失效 I-cache；`launch_test` 轮询回报行之前先 `dc civac`。两处 `ponytail:` 注释删除 |
| `guest/qemu_virt.dts` | VM0 的 hsm 节点加上这两个属性；`rk3588.dts` 不加 |
| `tests/host/guest_fdt_test.c` 等 | 用 RK3588 Service VM 的树作 host；9 个冲突与格式错误用例；`--host` 模式改为不期望 watchdog / vITS |
| `tests/host/board_dtb_test.c`（新） | 每块板编译一次（`-include` 该板的 `board.h`），核对该板 Service VM 的 DTB：vGIC、vuart 的地址与 SPI、hsm 上调线、`hyper,guest-watchdog`、`hyper,guest-its` 都等于 `board.h` 的值 |
| `tests/linux-gate.sha256` | initramfs 只替换 `/hyper-dm`，`f51b5f64` → `60e30648`，旧文件已备份 |

## 上板

ROC-RK3588-RT：hypervisor 与两份 DTB 与上一片逐字节相同，只换了 initramfs。仓库外的上板脚本在 VM0 里执行：

```sh
/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz \
    --bootargs 'earlycon=pl011,0xfeb50000 console=ttyAMA0 nokaslr hv.vm=2'
```

| 项目 | 结果 |
|---|---|
| VM2 启动 | earlycon 在 `0xfeb50000`，PSCI v1.1，GICv3，2 个 CPU，DM 的 PCI 总线（`pcie@3f000000`）枚举出 host bridge，DM 模拟的 PL031 注册为 `rtc0`，initramfs 正常解包 |
| shell | `vm2:~ #` 显示 `VM2-ALIVE 2 cpus`，`/proc/cmdline` 与传入的一致 |
| `vm_list` | VM0、VM1 在 pCPU 0-1 上 on，VM2 在 2-3 上 on |
| 收尾 | 断电重启回原系统 |

板上第一次就跑通。缓存维护是不是这次能起来的必要条件，没有做对照实验（去掉清理后再跑）来验证；按 booting.rst 加上它是正确做法。

## 验证

| gate | 结果 |
|---|---|
| 变异检查 | 让冲突检查失效后，`guest_fdt_test` 恰好 6 条冲突用例失败（GICD、GICR、vuart 地址、vuart SPI、watchdog SPI、vITS）；把 QEMU 树的 watchdog SPI 改成 11、RK3588 树的 vuart SPI 改成 334，`board_dtb_test` 两个板各报一条失败 |
| `make host-test` | rc=0（`guest_fdt` 87 条、`board_dtb` 两板各 7 条，`guest_fdt_compare` 三种模式都通过） |
| `make test` | ALL PASS |
| `make test-linux` | Linux XVM PASS；QEMU 上 VM2 的节点列表与之前相同（仍有 `watchdog@90c0000`、vITS） |
| x86 SVM / VMX | rc=0 / rc=0 |
| RK3588 构建 | rc=0 |
| 上板（审查修复后重跑） | VM2 进 shell，`vm_list` 三个 VM 都 on |

## 已知缺口（记录，不在本片）

- 板上 VM2 没有 vITS（`rk3588.dts` 不加 `hyper,guest-its`），PCI 只走 INTx；板上没有 vWDT。
- `model` 仍是 `hv-guest-qemu-virt`；vCPU 的 CPU `compatible` 仍取 Service VM 第一个 CPU 的。
- DM 的 virtio 设备（`--vcon`、`--vblk` 等）没有上板。

## 关卡②

独立只读审查（REVIEW.md，风险：中）结论为需修改：1 项 major、3 项 minor、1 项 nit，全部处理。

| # | 发现 | 处理 |
|---|---|---|
| 1 major | `board.h` 与设备树的一致性原来经 DM 常量间接核对，删掉常量后没有任何检查 | 新增 `board_dtb_test`，每块板一个；变异检查见上表 |
| 2 minor | host 树里 GICD 大小为 0，或大小越过 2^64，能绕过冲突检查 | GICD 大小为 0 直接拒绝；`overlap` 把越界的区间当作冲突；补 2 个用例 |
| 3 minor | 只取第一个 PL011，不看 `status` | 跳过 `status` 不是 okay 的节点 |
| 4 minor | spec D4 写的是对 Image、initrd、DTB 做 `dc cvac`，与代码（全部 RAM 做 `dc civac`）不符 | 按代码改正 spec 与图，并写明理由 |
| 5 nit | 报告占位 | 已填 |

审查修复改了 `fdt.c`，所以重新构建了 `hyper-dm`、重新换 initramfs，gate 与上板都重跑。
