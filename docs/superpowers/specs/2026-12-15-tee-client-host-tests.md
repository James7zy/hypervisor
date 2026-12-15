# TEE 客户端：补 host 测试，重复置位不再打印 registered

日期：2026-12-15｜Jira：HV-34（ARM，QEMU）｜时间盒：半天

## 为什么

[DM TEE 客户端报告](../../reports/2026-12-15-dm-tee-client.md) 列出了两条已知缺口：

1. **`vm_tee_client()` 和 DM `--tee` 的解析没有 host 测试**，只靠 `dm_tee` 这个 QEMU case 和 Linux 门禁的用法检查覆盖。改坏了要等分钟级的门禁才能发现。
2. **重复置位会再打一次 `registered`**：不发 SMC，但控制台多一行，日志计数会被干扰。

## 做（候选，RED 审计后定）

1. **host 测试 `--tee` 的解析**（devicemodel）：
    - `--tee` 不配 `--cpu_affinity`：用法错误 rc 2；
    - `--tee` 配上 `--cpu_affinity`：`launch_create` 传给 `vm_set_affinity` 的 flags 里带 `HV_HSM_AFFINITY_TEE`；
    - 不带 `--tee`：flags 里没有这一位。

   用已有的 DM host 测试框架（vmmapi_test、launch 相关测试），不为测试新增结构。
2. **host 测试 `vm_tee_client()`**：判定条件是 `service || arch.tee_client || config->tee`。它在 arm64 vm.c 里，RED 先审计能不能在 host 上测：
    - 能，就覆盖三个条件各自为真、以及都为假的情况；
    - 不能，就写明原因，保留由 QEMU 覆盖。
3. **重复置位不打印**：中介层在 `clients[vm_id]` 已经为真时直接短路返回，不打印 `registered`。
    - RED 审计 optee_med 的 host 测试能不能断言控制台输出；
    - 同时核对 tee_clients、dm_tee 这些 QEMU case 的 want 或计数是否依赖打印次数（例如 dm_tee 的 `VM2 registered ×6`、tee_clients 的 `VM1 registered ×2`），列出要同步改的地方。

## 不做

- SMC 在全局 `affinity_lock` 下执行：已接受。
- 仓库外工具的问题（日志按 case 命名、缺标记要等满 1800 s）：另行处理。

## 验收

1. host 测试先 RED、后 GREEN。
2. 如果第 3 项改了打印：跑 OP-TEE 的 tee、tee_clients、dm_tee、dm_tee_full，确认计数随之更新。
3. 全量关卡②。

## RED 之后补定
- **第 1 项（`--tee`）**：
    - 标志位已经由 vmmapi_test 的 `test_tee_launch` 覆盖：变异 1a（丢掉 TEE 位）和 1b（总是带上 TEE 位）都会被抓到。
    - 用法检查（不配 `--cpu_affinity` 时 rc 2）和 `--tee` → `ctx.tee` 的映射都在 `main()` 里，host 测不了，要测就得新建 harness，所以不做。它们仍由 Linux 门禁和 dm_tee 覆盖。
- **第 2 项（`vm_tee_client()`）**：
    - 它在 arm64 vm.c 里，那里有 sysreg、vgic 头文件和内联汇编，host 测不了，跳过。
    - QEMU 已经分别覆盖了三个条件：tee（Service VM）、tee_clients（静态客户端）、dm_tee（`config->tee`）。
- **第 3 项（重复置位）**：
    - 打印在 arm64 `tee_register` 里，中介层没有控制台钩子，所以改在 common 层：`vm_set_affinity` 只在 `tee != config->tee` 时才问 arch。重复置位就不再进入 `tee_register`。中介层自己的短路仍保留，作为第二道保护。
    - hypercall_test 从 450 条增加到 453 条，RED 有 2 条失败。RED 提交 `4ed2cb03`（在 develop `68f65b42` 上），GREEN 之后重放为 `9a0803e8`；feat 是 `6bcdac85`。
- **QEMU 计数不变**：
    - 没有任何流程会重复置位。
    - dm_tee 的 `VM2 registered ×6` 都来自真正的状态切换，或者来自 reset 时经 `vm_arch_reset` 的重新登记，不经过 `vm_set_affinity`。
- **接受的代价**：reset 时重新登记如果因为没有空位而失败，以前再置位一次会重试，现在不会了，只能 destroy 或者先清掉标志。
    - 这条重新登记失败的路径本来就是静默的（`(void)tee_register`），是已有缺口，不在本片范围内。
