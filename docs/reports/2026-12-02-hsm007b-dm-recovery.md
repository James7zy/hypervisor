# HSM-007/通用-b：DM 崩溃恢复 —— 切片报告

> 日期：2026-12-02。Linear [H-245](https://linear.app/jamestam/issue/H-245)（批次 DM-Core 动态部分）。设计见
> [spec](../superpowers/specs/2026-12-02-hsm007b-dm-recovery-design.md)，原理见 [devlog](../devlog/2026-12-02-hsm007b-dm-recovery.md)。

## 交付

| commit | 内容 |
|---|---|
| `3cb668b` | Linux gate 新步骤（持有请求的 DM 被 `kill -9`，别的 fd 完成被拒，新 DM 接管）；`hsm_test steal`；`hyper-dm --hold` |
| `fe3d91e` | HSM：`dm_file` / `owner[]`、WAIT 与 COMPLETE 的 EPERM、`release()` 放回队列、未附着消费者的接管；initramfs 校验值 |

## 验证

- RED（旧模块 + 新测试）：`make test-linux` 失败于 `AssertionError: HSM: vm0 steal rc 0`——旧模块让别的 fd 完成了被持有的槽。
- 修正前单次 `make test-linux`：通过（“H-245: held slot 0, steal EPERM, restarted DM served it”）。
- GREEN：`make host-test` 通过、`make test` 32 项 ALL PASS（`build/test-*` 清空后从零构建，pause-fault 的“service reported quiescence FAIL”是预期的受控红；在与 `fe3d91e` 只差 gate 脚本的 `d5a60e9` 上）；`make test-linux` 在最终 `fe3d91e` 上 ×3 全 PASS（“H-245: held slot 1, steal EPERM, restarted DM served it”，DM-007 hvc0 回显 tx 12 rx 12）。

## 门禁里出现过的一次失败

修正后的第一次全量门禁里，三次 `make test-linux` 都在新步骤失败：恢复轮询匹配到了 “HSM: vm1 probe rc ” 而结果数字还没
到（串口输出分块到达），于是断言读到的是不完整的一行。行为本身正确（日志里新 DM 正常服务）；改为等完整的一行
（正则带数字与换行）后再判断。只改了 gate 脚本，所以 `make host-test` 与 `make test` 的结果（同一份 hypervisor / HSM）
仍然有效，`make test-linux` 在最终提交上重跑三次。

## 关卡②（`REVIEW.md`，R2：内核模块的并发与资源生命周期）

结论 changes requested（1 major，在 gate 里），全部处理：

1. **major** 恢复轮询看的是整份 transcript，而 DM-010 那一步已经打印过同样的 `probe rc 0`，循环第一次就退出：没有真正检查
   重启后 VM1 恢复，且紧接着的 SIGTERM 可能在新 DM 服务完之前到达，偶发失败。**已修**：从发送 probe 之前的位置开始看，
   并断言重启后的结果是 0。
2. minor：非附着 fd 的 WAIT 要等到下一个请求才返回 EPERM。**已改**为睡眠前先检查。
3. minor：STOP 后 `dm_file` 留着可能已释放的指针（审查确认无 ABA 可被利用）。**已改**：STOP 时清空，“只在运行时非空”。
4. nit：`hsm_io_outstanding` 的注释补上 `release()` 的反向移动与锁。
5. nit：测试提交含产品代码里的测试钩子（`--hold`），可接受。

审查确认：锁的顺序与可睡眠性、内核线程只对 PENDING 槽置 ready（与 in_dm 不相交）、`owner[]` 与 `in_dm` 的不变式、
`release()` 在文件释放前清空指针（无 ABA）、接管路径的条件、`kill -9` 在 WAIT 中途、非 DM fd 的 release、既有用户
（`hsm_test dm`、hyper-dm）都在同一个 fd 上 ATTACH / WAIT / COMPLETE。

## 已知缺口

- 至少一次语义；新 DM 不继承设备状态；所有权跟着 `struct file`；不自动重启 DM（见 spec）。

## 度量

派发 subagent 1 次（关卡② 审查）；打回 1 次（1 major + 2 minor + 2 nit 全部处理）；gate 修复 1 次（恢复轮询读到不完整的一行）；Linux gate 3/3。
