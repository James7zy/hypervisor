# DM-006/ARM：virtio-mmio v2 传输层 —— 切片报告

> 日期：2026-12-01。Linear [H-237](https://linear.app/jamestam/issue/H-237)（父票 DM-006 / H-153，批次 DM-Core 静态部分）。
> 设计见 [spec](../superpowers/specs/2026-12-01-dm006-arm-virtio-mmio-design.md)，原理见 [devlog](../devlog/2026-12-01-dm006-arm-virtio-mmio.md)。

## 交付

| commit | 内容 |
|---|---|
| `e4b8e78` | host `virtio_mmio_test`（经区间表驱动全部寄存器：标识、feature 窗口与协商、队列长度与地址、就绪、DRIVER_OK 前后的通知、中断脉冲 / 状态 / ACK、配置空间转发与越界、SHMLen、宽度规则、复位含 `0x100`）；Linux gate 的 DM-006/ARM 步骤 |
| `1634efb` | `hw/virtio_mmio.{c,h}`、`virtio_base.transport_dev`、vmmapi `vm_set_gsi_irq`、virtio 测试设备、只给 VM1 的设备树节点（`-DHV_VM`）、guest 内核 `VIRTIO=m` `VIRTIO_MMIO=m`；`tests/linux-gate.sha256` 第 1、2 行 |

## 验证

- RED（测试提交，旧实现）：`build/host/virtio_mmio_test` 无法构建（`devicemodel/hw/virtio_mmio.c` 不存在）。
- 评审前（`be8621b`）：`make test-linux` 3/3，三次都是 `virtio0 0xffff 0x52505948 0x00000001` 与
  `io_req 8 unhandled 0 hsm 8`；`make host-test` 全绿。
- 交叉编译发现：工具链 sysroot 的 `linux/virtio_mmio.h` 比主机的旧，没有 SHM 寄存器，`virtio_mmio.h` 补了
  两个后备定义。
- GREEN（`1634efb`，`build/test-*` 清空后从零构建）：`make host-test` 全绿（`virtio_mmio_test` 108 项）；
  `make test-linux` 连跑 3 次 `Linux XVM PASS`，三次都是 `virtio0 0xffff 0x52505948 0x00000001` 与
  `io_req 8 unhandled 0 hsm 8`；`make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是
  `test-qemu-pause-fault` 的受控红（预期）。

## 关卡②（`REVIEW.md`，R1；新增信任边界：guest 控制的 MMIO 进入 Service VM 的 DM）

结论 changes requested，全部当场修复：

1. **major M1** 配置空间不做校验就交给后端：8 字节或越界访问直接到 `cfgread/cfgwrite`，读缓冲是 4 字节的
   `uint32_t`。ACRN 的校验在传输层、后端直接 `memcpy`；DM-007 移植 console 后端时会变成 Service VM 里 DM 的
   堆越读和栈溢出。**已修**：宽度 1/2/4 且 `offset + size <= cfgsize` 才转发；`cfgsize` 超过窗口的后端初始化时
   被拒；加了 host 断言。
2. minor：Status 复位对核心与传输层用了两个值（`0x100` 只复位了核心）。**已修**，加断言。
3. minor：SHMLen 读 0 而非 -1，Linux 会以为有长度为 0 的共享内存区。**已修**。
4. minor：gate 计数 `>= 5` 太松。**已改为恰好 8**（Linux 6.12 的探测路径固定，评审前三次也都是 8）。
5. minor：Makefile 注释过时（两份 DTB 不再“只差 bootargs”）。**已改**。

审查确认：寄存器语义与 virtio 1.x §4.2.2、Linux 6.12 驱动一致；6.12 的 `vm_reset` 只写不轮询，virtio 总线与
`virtio_mmio` 没有 shutdown 钩子，DM 停后 VM1 关机不会碰设备；guest 控制的选择字 / 通知号 / 窗口偏移都有界；
中断线 97（SPI 65，边沿）与 DT 一致、可路由、不与 45/46/96 冲突；IPA `0x0b000000` 确实不在 VM1 的 Stage-2
与 EL2 区域内；内核配置只多了 virtio 相关项；两条 sha256 与镜像内容一致。

## 已知缺口

- gate 不覆盖中断（没有驱动认领测试设备）；DM-007 的 console 第一次真正用到。
- DM 没附着时 VM1 加载驱动会阻塞 vCPU（写进 spec 与 devlog）；DM 崩溃恢复 H-245。
- DM 读写 VM1 内存：H-246。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（1 major + 4 minor 全修）；gate 修复 0 次（交叉编译头文件差异在
提交前发现）；Linux gate 3/3（两轮各 3/3）。
