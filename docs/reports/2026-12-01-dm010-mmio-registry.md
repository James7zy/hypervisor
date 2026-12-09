# DM-010：MMIO 设备注册表 —— 切片报告

> 日期：2026-12-01。Linear [H-162](https://linear.app/jamestam/issue/H-162)（批次 DM-Core 静态部分）。
> 设计见 [spec](../superpowers/specs/2026-12-01-dm010-mmio-registry-design.md)，原理见 [devlog](../devlog/2026-12-01-dm010-mmio-registry.md)。

## 交付

| commit | 内容 |
|---|---|
| `803ca68` | host `mem_test`（注册校验、整段命中、跨界 / 未命中、回调参数、失败不写回、地址空间顶端、注销、表满）；`dm_test` 加“注册设备优先于空总线”；Linux gate 的 DM-010 步骤 |
| `2c056e4` | `mem.{h,c}`（ACRN 接口与字段顺序）、`hw/testdev.c`、`dm_emulate_mmio` 接表与未命中日志限速、`--test-dev`；`hsm.c` 的崩溃恢复注释改指 H-245；`tests/linux-gate.sha256` 第 2 行 |

## 验证

- RED（测试提交，旧实现）：`build/host/mem_test` 无法构建（`devicemodel/core/mem.c` 不存在）。
- 提交前自查：`mem_test` 33 项、`dm_test` 29 项通过；`make dm`、`make hsm` 通过。
- GREEN（`2c056e4`，`build/test-*` 清空后从零构建）：`make host-test` 全绿（`mem_test` 33 项、`dm_test` 29 项）；
  `make test-linux` 连跑 3 次 `Linux XVM PASS`，三次 DM-010 步骤都是 `dm: vm1 stopped, io_req 2 unhandled 0 hsm 2`
  （DM-001、XL-005 步骤同样 3/3）；`make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是
  `test-qemu-pause-fault` 的受控红（预期）。

## 关卡②（`REVIEW.md`，R1）

结论 changes requested：

1. **major** `mem.h` 声称与 ACRN 兼容，却去掉了 `flags`；ACRN 的每个注册者都写 `mr.flags = MEM_F_RW`，
   vendor 过来会编不过；以后再在第 2 位插字段会打破所有按位置的初始化。**已修**：按 ACRN 顺序加回
   `flags` 与 `MEM_F_RW`（接受不执行），三处初始化改为指定初始化。
2. minor：`mem_test` 没钉住“区间结束于地址空间顶端”和“失败的读不写回”。**已补**。
3. minor：未命中日志限速没有测试。**豁免并写进 spec**：单个计数分支，评审目视确认正确（16 行、后缀只出现
   一次、按进程计数，不影响 DM-001 步骤）。
4. minor：spec 写测试设备“写记下值”，实现是丢弃。**已改 spec**。
5. nit：设备失败也记成 “unhandled”；`testdev_init` 声明在 `dm.h`。未改。

审查确认无问题的点：`last_byte` 的回绕判断与重叠判断（含结束于 `~0`）；整段包含检查；`MEM_F_READ/WRITE`
取值与 ACRN 相同；只在读成功时写回；表满不破坏已有项；`register_mem` 的 `const` 兼容 ACRN 的调用者；
gate 步骤的顺序（DM-001 步骤已断言消费者停下）与 `probe rc 0` 确实证明了分发。

## 已知缺口

- DM 持有请求时崩溃让 vCPU 卡住：H-245（DM-Core 动态部分之前）。
- 线性表与无锁（见 ponytail）；ACRN 的 fallback 表、`MEM_F_IMMUTABLE` 未实现。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（1 major + 3 minor，1 条豁免）；gate 修复 0 次；Linux gate 3/3。
