# DM-004/ARM：ARM guest 的 IPA 布局与 DM 生成的设备树 —— 切片报告

> 日期：2026-12-02。Linear [H-241](https://linear.app/jamestam/issue/H-241)（批次 DM-Core 动态部分）。决定见
> [ADR-0039](../adr/0039-dm-builds-arm-guest-device-tree.md)，设计见 [spec](../superpowers/specs/2026-12-02-dm004arm-guest-layout-design.md)，
> 原理见 [devlog](../devlog/2026-12-02-dm004arm-guest-layout.md)。

## 交付

| commit | 内容 |
|---|---|
| `83890f7` | host：`guest_fdt_test`（头部、容量、边界）、`guest_fdt_compare.py`（与 `HV_VM=2` 的 DTS 逐节点比较）、`stage2_build_test` 布局对照、`vmmapi_test` 新指令序列；Linux gate 每轮期望 DTB 在 `x0`；initramfs 校验值 |
| `c417c7a` | DM：`guest_layout.h`、`fdt.c`（只写 FDT Builder 与 `guest_fdt_build`）、`--launch-test` 写 DTB 并核对；Makefile；`vm_configs[2]` 注释 |

## 验证

- 最小 guest 的 12 条指令与本地 GNU as 输出逐字一致（host 测试钉住）。
- 变异：删 `interrupt-parent` → `guest_fdt_compare` FAIL；把 `vm_configs[2]` 的窗口减半 → `stage2_build_test` FAIL。评审另做了
  删 `timer` 节点、改 timer 中断标志、改 `apb-clk` 频率三种，都被抓到。
- 评审 minor 之前的 `a8b0f94`：`make host-test` 0、`make test` 0（从零构建；pause-fault 的 quiescence FAIL 是预期的受控红）、
  `make test-linux` 3/3，每轮 “dm: vm2 found our 1612-byte device tree at x0 = 0x42000000”。
- GREEN（最终 `c417c7a`）：`make host-test` 0；`make test-linux` 3/3 PASS（镜像 sha256 前置校验一致），每轮同上。两轮 128 MB 拉起仍是 1.3–1.4 s。评审 minor 只改 DM 与 host 测试，未重跑 `make test`

## 关卡①（设计评审）

**approve with changes**，2 个 major 与 7 个 minor，全部并入 ADR-0039 与实现：

1. major：只比地址不比连线（`interrupt-parent`、phandle、时钟、timer PPI）。**已改**：用 `dtc` 把 DM 的树与 `qemu_virt.dts`
   （`HV_VM=2`）逐节点比较。
2. major：布局对照的是 `board.h` 而不是 `vm_configs[2]`。**已改**：在链接 `vm_configs.c` 的 `stage2_build_test` 里对照入口、
   DTB 地址、窗口与 `VCPUS_PER_VM`。
3. minor：指令缓冲不够（14 个字）、`ldr [x0]` 必须在 `x0` 被覆盖之前——**已处理**。
4. minor：guest MMU 关时写是 Device 类型，用 `dsb sy`；DM 用 acquire 读魔数；与自己写下的 DTB 前 4 字节比较——**已处理**。
5. minor：ADR 以并不存在的 `--mem` 为理由——**已改**为 RAM、bootargs、initrd 与设备都由 DM 运行期决定。
6. minor：RAM 下限（至少盖住 DTB），并记下 DM-002/ARM 要查 Image 的 `image_size`——**已处理**。
7. minor：字符串去重是多余的——**已删**；保留表终止项、`last_comp_version` 16——已是如此。
8. minor：`dtc` 缺失时的报错——沿用构建 guest DTB 的检查；host-test 用宿主 `cpp`，不需要交叉工具链。

## 关卡②（`REVIEW.md`，R1：DM 用户态与测试，hypervisor 只改注释）

**approve with changes**，5 个 minor，全部处理：

1. `guest_layout.h` 注释指错了对照测试。**已改**。
2. `fdt.c` 注释说与 VM1 的节点相同（VM1 还有 virtio 节点）。**已改**为 `HV_VM=2`。
3. `launch_test` 没有检查 RAM 就在 `GUEST_RAM_BASE`，否则 memory 节点会说错。**已加**检查。
4. 缓存注释只说了一个方向。**已补**“轮询前作废回报行”。
5. 缺两个边界（`nr_vcpus = 9` 拒绝、RAM 恰好最小值接受）。**已补**（另加 `nr_vcpus = 8` 接受）。

审查确认：FDT 头部各字段、对齐、字符串块偏移、`put()` 无下溢、出错时不留可用的 DTB；指令序列；内存序；`dtb_len == 0`
时仍销毁 VM 并解除内存；第二轮不会因第一轮的残留通过；比较脚本不会静默通过；Makefile 的 `CPP := cpp` 只作用于参考 DTB。

## 已知缺口

- ADR-0039 列出的：virtio-mmio 节点（DM-005）、vCPU 数写死为 2、入口与 `x0` 由 `vm_configs[2]` 决定、真机缓存维护（DM-002/ARM）。
- guest 真正读 memory 节点（MemTotal ≈ 128 MB）要到 DM-002/ARM 启动 Linux 时证明。

## 度量

派发 subagent 2 次（关卡①、关卡②）；打回 0 次；gate 修复 0 次；Linux gate 共 6 次（`a8b0f94` 3 次、`c417c7a` 3 次），全部通过。
