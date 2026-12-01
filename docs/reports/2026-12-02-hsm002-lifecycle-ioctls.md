# HSM-002（第二片）：VM 生命周期 ioctl —— 切片报告

> 日期：2026-12-02。Linear [H-110](https://linear.app/jamestam/issue/H-110)（批次 DM-Core 动态部分）。设计见
> [spec](../superpowers/specs/2026-12-02-hsm002-lifecycle-ioctls-design.md)，原理见 [devlog](../devlog/2026-12-02-hsm002-lifecycle-ioctls.md)，
> 决定见 [ADR-0037 HSM-002 修订](../adr/0037-vm-lifecycle-state-machine.md)。

## 交付

| commit | 内容 |
|---|---|
| `f40277b` | Linux gate：VM1 被拒（EPERM）；VM1 poweroff 后经 ioctl 走完整生命周期、非法迁移与“消费者在服务时”被拒；`hsm_test` 的 lifecycle / vmop；版本 1.2 |
| `f130c85` | 四个 ioctl、ABI 1.2、查询字宏、RESET / DESTROY 的消费者检查；hypervisor 一处注释更正；initramfs 校验值 |

## 验证

- 修正前单次 `make test-linux`：通过（“HSM-002: VM1 off -> destroy, create, start, destroy via ioctls”）。
- 变体：去掉消费者检查的模块 → `make test-linux` 失败，“destroy attached rc 0”（应为 -16），后面的步骤随之错位。
- GREEN：`make host-test` 通过、`make test` 32 项 ALL PASS（`build/test-*` 清空后从零构建；pause-fault 的“service reported quiescence FAIL”是预期的受控红；在与 `f130c85` 只差 initramfs 校验值的 `e363af8` 上）；`make test-linux` 在最终 `f130c85` 上 ×3 全 PASS（HSM-002、H-245、DM-007 各步）。

## 门禁里出现过的一次失败

变体运行之后重新编译了真正的模块，但 HSM 模块的重新编译在字节上不可复现，initramfs 的 sha256 与提交里的校验值不一致，
三次 `make test-linux` 都在前置的镜像校验处停下（`image hash != tests/linux-gate.sha256`），没有进入用例。把校验值更新到
最终的镜像并并入实现提交后重跑。教训：变体检查之后必须重新计算并提交校验值，而不是假设重新编译出同样的字节。

## 关卡②（`REVIEW.md`，R2：把 destroy / reset 暴露给用户态，与 io_req 消费者交互）

结论 changes requested（1 major），全部处理：

1. **major** 消费者仍附着在某个 VM 上时 destroy / reset 它：hypervisor 释放了 io_req 槽，消费者还欠着请求——之后的
   COMPLETE 写到新一代 VM 的请求上（旧值被应用），或 DONE / STOP 永远 EBUSY。**已修**：持消费者锁时检查，EBUSY；
   gate 补“消费者附着时 destroy / reset 被拒”；去掉检查的变体失败。
2. minor：`printf` 实参求值顺序未定义，gate 依赖 `vm_op` 先执行。**已改**为先存局部变量。
3. minor：create 的启动行可能插进上一行还在发送的 HSM 输出。**已改**：create 前 `fflush` + `tcdrain`。
4. minor：hypervisor 注释与 ADR 把运行期配置记在 HSM-002 名下。**已改**为 DM-004（ADR-0037 HSM-002 修订 3）。
5. minor：uapi 注释的错误码不全。**已补**（ENODEV、ENOSYS、消费者、DM 义务）。
6. 记录：缓存维护的真机缺口（报告与 spec）。

审查确认：ioctl 号不冲突、hypercall 号与 hypervisor 一致、查询字宏一致、错误码映射、旧 hypervisor 返回 ENOSYS、
ABI 1.2、destroy 后对端 RAM 窗口仍有效、gate 时序（online 1 确定、`b .` 的暂停可靠）。

## 已知缺口

- 创建 vCPU / 设置寄存器（不做，见 spec）；运行期配置（DM-004）；镜像装载与缓存维护（DM-002/ARM）。
- 真机：写入后启动前的 D-cache 清理与 I-cache 作废。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（1 major + 5 minor 全部处理）；gate 修复 1 次（写映射需要可写 fd、
过滤 hypervisor 启动行；变体之后重新计算 initramfs 校验值）；Linux gate 3/3。
