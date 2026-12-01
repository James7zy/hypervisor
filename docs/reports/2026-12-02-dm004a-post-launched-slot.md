# DM-004/通用 片 A：post-launched 槽位与放宽的 MEM_REGION —— 切片报告

> 日期：2026-12-02。Linear [H-239](https://linear.app/jamestam/issue/H-239)（批次 DM-Core 动态部分）。决定见
> [ADR-0038](../adr/0038-dm-launched-vm-ram-from-service-vm.md)，设计见 [spec](../superpowers/specs/2026-12-02-dm004-guest-ram-design.md)，
> 原理见 [devlog](../devlog/2026-12-02-dm004a-post-launched-slot.md)。本票两片，本文是片 A；H-239 保持 In Progress。

## 交付

| commit | 内容 |
|---|---|
| `f9d71e1` | host：`hypercall`（post-launched 映射规则）、`stage2_build`（无 RAM 建表、自检、对端拒绝）；Linux gate（VM2 行、VM0 内存）；`hsm_test` 的不存在 VM 改用 3 |
| `7ff9ab0` | `load_order`、`vm_init` 跳过、`stage2_build` 不映射 RAM、`MEM_REGION` 规则、VM2 槽位、VM0 768 MB |

## 关卡①（设计）

ADR-0038 设计评审：approve with changes。并入的主要修改：不用 `ram_pa = 0` 哨兵；HSM 只在销毁成功后解除固定；
CREATED 规则同时要求 HSM 侧不等静默；post-launched 窗口必须被强制；VM0 变大不能影响共用设备树的 VM1；写明 VM2 的
配置、不做设备树 / 装载、单消费者等已知缺口。

## 验证

- 变体：post-launched 也映射 RAM → `stage2_build` 三处失败。审查者的变体：去掉窗口检查、去掉 CREATED 放行、窗口末端
  差一、去掉 EMPTY 规则、去掉对端拒绝、自检期望满 RAM——都被杀死；“`len > mem_size`”与“自检对 post-launched 接受任意
  RAM 字节”两个变体原先存活，已补测试（m1、m2）。
- GREEN：`make host-test` 通过、`make test` 32 项 ALL PASS（`build/test-*` 清空后从零构建；pause-fault 的“service reported quiescence FAIL”是预期的受控红）、`make test-linux` ×3 全 PASS（含 VM2 行、VM0 内存、HSM-002 各步）——均在 `ad250f4` 上；评审修正（两条 host 测试、一条注释）之后在最终 `7ff9ab0` 上重跑 `make host-test` 通过（`hypercall` 234、`stage2_build` 18412 / 14524 条断言），m2 的变体在新测试下失败。

## 关卡②（`REVIEW.md`，R3：Stage-2 建表、自检、MEM_REGION 隔离规则）

结论 **approve**，无 blocking / major；4 个 minor：

1. m1：没有覆盖“不回绕但大于窗口的 len”。**已补**。
2. m2：注入的 RAM 叶子被别的检查挡住，没有钉住“post-launched 必须 0 字节 RAM”这一条。**已补**（用 `s2_map` 放一个合法形状的叶子）。
3. m3：VM1 配置注释仍说 pCPU2/3 空闲。**已改**。
4. m4：观察——焦点切到 EMPTY 的 VM2 会卡住控制台（新建 H-249）；对 EMPTY 槽先 ASSIGN 再 create 会丢直通绑定（补到 H-248）；
   `guest_insn_fetch` 缺口（ADR-0038 已记）；没有直接断言 VM2 启动时 `lc == EMPTY`（片 B 的 create 会发现）。

审查确认：所有遍历 `NR_VMS` 的路径看到 EMPTY 的 VM2 都安全；从未 create 过的槽位走 create 与 H-245 重建 VM1 同一路径；
VM0 768 MB 在 EL2 stage-1、装载地址、VM1、对端窗口、HSM-004 测试地址上都一致；窗口算术不会溢出；CREATED 放行对静态
VM 也安全。

## 已知缺口

- 片 B（SET_MEMSEG、DM 分配、gate）；ADR-0038 列出的缺口；H-249；H-248 的补充。

## 度量

派发 subagent 2 次（关卡①设计评审、关卡②审查）；打回 0 次（approve，minor 已处理）；gate 修复 0 次；Linux gate 3/3。
