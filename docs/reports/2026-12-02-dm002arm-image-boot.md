# DM-002/ARM：DM 装载 ARM64 Image 并启动 VM2 的 Linux —— 切片报告

> 日期：2026-12-02。Linear [H-240](https://linear.app/jamestam/issue/H-240)（批次 DM-Core 动态部分）。设计见
> [spec](../superpowers/specs/2026-12-02-dm002arm-image-boot-design.md)，原理见 [devlog](../devlog/2026-12-02-dm002arm-image-boot.md)；
> 前提 [ADR-0038](../adr/0038-dm-launched-vm-ram-from-service-vm.md)、[ADR-0039](../adr/0039-dm-builds-arm-guest-device-tree.md)。

**批次出口达成**：DM 运行期创建的 VM2 进入 Linux shell（MemTotal 120 MB，CPU `0-1`）。

## 交付

| commit | 内容 |
|---|---|
| `8d3daab` | Linux gate：DM 启动 VM2 的 Linux 到 shell、检查 cmdline / CPU / 内存、结束 DM；之后的 launch test 复用槽位；最小 guest 先做 ISV=0 读；host 测试 `image_check` 边界与新指令；initramfs 带 `/vm2/Image` 与 `/vm2/initrd.cpio.gz` |
| `781c53a` | hypervisor：post-launched VM 的 ISV=0 取指窗口换成 Service VM 分区 |
| `da5d6e8` | DM：`--kernel/--ramdisk/--bootargs`、`image_check`、`load_file`、`launch_boot`；`launch_create / launch_stop` 共用；VM2 入口改为 `0x4000_0000` |

## 验证

- 最小 guest 的 15 条指令与本地 GNU as 输出逐字一致；`image_check` 的 11 个边界（magic、大端、`image_size` 为 0、
  `text_offset` 非 0、刚好放下、bss 或文件越过 DTB、头不全）。
- 变异：去掉 `781c53a` 的修复 → VM2 的 Linux 仍进 shell（Linux 不做 ISV=0 的 MMIO），但随后的 launch test 在 UARTIFLS
  的读上停住（`[hv] s2 fault ... ipa=0x9000034`，`dm: vm2 magic not seen`），gate 红。
- 试跑（关卡①评审之前）：`make test-linux` 1 次 PASS，VM2 第一次就进了 shell。
- 评审 minor 之前的 `8cd4b49`：`make host-test` 0、`make test` 0（从零构建；pause-fault 的 quiescence FAIL 是预期的受控红）、
  `make test-linux` 3/3，每轮 “DM-002/ARM: VM2 Linux reached its shell, MemTotal 120 MB, CPUs 0-1”，随后同一槽位两轮 launch test 通过。
- GREEN（最终 `da5d6e8`）：`make host-test` 0；`make test-linux` 3/3（镜像 sha256 前置校验一致），DM 的退出码经 `wait` 断言为 0。
  minor 对 hypervisor 只改注释，未重跑 `make test`。

## 关卡①（设计评审，R2）

**approve with changes**，2 个 major 与 3 个 minor，全部处理：

1. major（流程）：关卡①通过之前已经开始实现。**记录在此**：实现与评审并行，关卡②按已批准的 spec 审 diff。
   上一张票（DM-004/ARM）也是如此（写入器在评审期间写好）。今后按 loop 等关卡①的结论再动手。
2. major（验证）：这是第一次销毁一个运行中的中断驱动 guest；挂起的 vCPU 可能把虚拟定时器留在 pCPU 上，销毁后的槽位能否
   再用没有测过。**已改**：gate 先启动 / 销毁 VM2 的 Linux，再在同一槽位跑两轮 launch test——三次都通过，没有出现残留定时器的问题。
3. minor：DM 刚启动就聚焦 VM2，会往没人读的 vuart 里打字（H-249 的形态）。**已改**：先等 VM2 的 shell 横幅再聚焦。
4. minor：ADR-0038 也写着 `0x4008_0000`，`guest_insn_fetch` 缺口要标为已关。**已改**。
5. minor：在 spec 里写明取指窗口与 MAP 的来源边界一致。**已写**。

## 关卡②（`REVIEW.md`）

**approve with changes**（R3：hypervisor 放宽了 EL2 代 guest 读取的 PA 范围，是隔离问题），无 blocking / major；3 个 minor，全部处理：

1. gate 不看 DM 的退出码：暂停超时时 DM 不打印，只要随后销毁成功 gate 就会通过。**已改**：`kill` 后 `wait` 取退出码
   （`q.command` 断言为 0），DM 在暂停失败时也打印 `dm: vmN pause: ...`。
2. 装载期间收到信号仍会启动 VM。**已改**：启动前看 `*stop`，返回 `-EINTR`，不启动。
3. `data_abort.c` 的注释没写出它与 `hypercall.c` MAP 来源边界的耦合、“EL2 能读”说得太宽。**已改**，两处注释互相指向。

审查确认：`load_file` 的 EINTR / 文件缩短 / fd 关闭 / 边界、`image_check` 在 DM 私有内存里校验（guest 改不了）、bss 落在
全新的匿名映射里（全零）、`launch_boot` 每条失败路径都销毁并解除内存、`main.c` 的参数边界与互斥、VM0 的分区整体在 EL2
`L1[2]` 恒等映射内、入口两侧一致。

## 已知缺口

- 静态 VM 的入口仍是 `0x4008_0000`（能跑；不合启动约定的字面要求）。
- guest 自己关机 / 重启的 lifeline 处理归 DM-003；DM 没有设备（DM-005）；真机缓存维护；DM 退出后 VM 无人管（信号是唯一的停法）。

## 度量

派发 subagent 2 次（关卡①、关卡②）；打回 0 次；gate 修复 0 次；Linux gate 共 8 次：试跑 1 次、变异 1 次（按预期红）、`8cd4b49` 3 次、`da5d6e8` 3 次。
