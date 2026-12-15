# TEE 客户端：重复置位不再问 arch，补 host 测试的审计：切片报告

> 日期：2026-12-15。OP-TEE 中介层（Jira HV-34，ARM，QEMU）。补 [DM TEE 客户端报告](2026-12-15-dm-tee-client.md)的两条已知缺口：“重复置位会再打一次 `registered`”，以及“`vm_tee_client()` 与 `--tee` 的解析没有 host 测试”。设计见 [spec](../superpowers/specs/2026-12-15-tee-client-host-tests.md)。

## 为什么要做

- 对已经是客户端的 VM 再发一次带 TEE 的 `VM_SET_AFFINITY`，`vm_set_affinity` 仍会问 `vm_arch_tee`。中介层在 `clients[]` 已有时短路、不发第二次 SMC，但 arm64 `tee_register` 照样打印 `[hv] optee: VMn registered`，控制台多一行，日志计数会被干扰。
- `--tee` 的解析和 `vm_tee_client()` 只有分钟级的 QEMU 覆盖。

## 改了什么

| commit | 内容 |
|---|---|
| `6bcdac85` | `vm_lifecycle.c` 的 `vm_set_affinity` 只在 `tee != m->config->tee` 时问 `vm_arch_tee`（原来是 `tee \|\| m->config->tee`）；`vm.h` 注释同步。2 个文件，+5/-4。 |
| `9a0803e8` | `hypercall_test`：重复置位（单独，或连同 real-time 与 PMU）回 OK、仍是客户端，钩子的调用次数和最后一次请求都不变。450 → 453 条断言。1 个文件，+6/-1。 |

### 设计

- **改在 common 层**：打印在 arm64 `tee_register` 里，中介层没有控制台钩子可测，所以在 `vm_set_affinity` 里挡掉“没有变化”的请求。置位、清位、各种拒绝都和以前一样；中介层自己的短路保留，作为第二道保护。
- **第 1 项（`--tee`）**：传给 affinity 的 `HV_HSM_AFFINITY_TEE` 位已经由 `vmmapi_test` 的 `test_tee_launch` 钉住。`--tee` 不配 `--cpu_affinity` 的用法检查（rc 2）和解析写在 `main.c:146-161` 的 `main()` 里，host 测它们得新建结构，不做；仍由 Linux 门禁和 `dm_tee` 覆盖。
- **第 2 项（`vm_tee_client()`）**：arm64 `vm.c:45-48` 的一行或运算，所在文件拉进 sysreg、vgic、gic 头文件，host 编不了。三个条件分别由 QEMU 的 `tee`（Service VM）、`tee_clients`（静态客户端）、`dm_tee`（`config->tee`）覆盖。

```mermaid
sequenceDiagram
    participant DM as Service VM（hsm_test / DM）
    participant LC as vm_set_affinity
    participant A as arm64 vm_arch_tee / tee_register
    participant M as optee_med
    DM->>LC: VM_SET_AFFINITY 带 TEE（VM2 不是客户端）
    LC->>A: vm_arch_tee(m, true)
    A->>M: VM_CREATED
    A-->>LC: OK，控制台 [hv] optee: VM2 registered
    Note over LC: config->tee = 1
    DM->>LC: 再发一次带 TEE 的 VM_SET_AFFINITY
    LC->>LC: tee == config->tee，不问 arch
    LC-->>DM: OK，没有第二行 registered
```

### 设计模式

- 不新增结构：模板方法 `vm_set_affinity` 最后问 arch 钩子的做法不变，只收紧了调用条件。

## 验证

- **host 测试**：`hypercall_test` 453 条断言；`make host-test` 共 95 行 PASS。
- **RED**：RED 提交 `4ed2cb03` 在 develop `68f65b42` 上（`hv-artifacts/teehost/red-all.txt`），GREEN 之后重放为 `9a0803e8`：

```
FAIL tests/host/hypercall_test.c:831: n_tee_on == 4 && tee_last == -1 && vm2->config->tee
FAIL tests/host/hypercall_test.c:837: n_tee_on == 4 && tee_last == -1
hypercall FAIL (453 assertions)
```

- **变异**：审查者构造的 4 个变异都被测到：还原成旧条件、`tee && !config->tee`、总是问、从不问。审计时另做的 DM 变异（`hv-artifacts/teehost/mutants.txt`）：1a（丢掉 TEE 位）、1b（总是带 TEE 位）都让 `vmmapi_test` 失败；1c（去掉 `main.c` 的用法检查）host 测试照样通过，印证它只有门禁覆盖。
- **OP-TEE QEMU 环境**（`optee.sum`），候选 `9a0803e8`，4 个 case 全部 rc=0：

```
head 9a0803e8 optee tee rc=0 time=118s
head 9a0803e8 optee tee_clients rc=0 time=99s
head 9a0803e8 optee dm_tee flash-g2.bin rc=0 time=48s
head 9a0803e8 optee dm_tee_full rc=0 time=17s
```

  - `tee`：`optee-run.sh` 开始强制检查 `tee.txt` 之后的第一次正式运行，29 项 PASS，`ALL PASS`。
  - `tee_clients`：`ALL PASS`。
  - `dm_tee`：`[hv] optee: VM2 registered` 恰好 6 次，与上一片相同；VM2 的 `Added guest 3` / `Removing guest 3` 顺序仍恰好是 `ARARARARARAR`。没有流程会重复置位，这 6 次都来自真正的状态切换，或 reset 时经 `vm_arch_reset` 的重新登记。
  - `dm_tee_full`：`no room for VM2` 4 次、`no room in OP-TEE for another guest` 2 次、安全侧只有 `Added guest 1`、`Added guest 2`，与上一片相同。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/teehost/`（`sum`、各项 `*.log`、`optee-*.log`、`pins.log`）。候选 `9a0803e8`，8 项全部 rc=0：

```
head 9a0803e8 make test-linux rc=0 time=348s
head 9a0803e8 make host-test rc=0 time=7s
head 9a0803e8 make test rc=0 time=798s
head 9a0803e8 make test-x86 (svm) rc=0 time=127s
head 9a0803e8 make X86=vmx test-x86 rc=0 time=111s
head 9a0803e8 rk3588 build rc=0 time=8s
head 9a0803e8 make test-x86-dm (svm) rc=0 time=102s
head 9a0803e8 make X86=vmx test-x86-dm rc=0 time=51s
```

- Linux 门禁断言 `--tee` 在普通 QEMU 下被拒（`dm: vm2 affinity 3,2: Invalid argument`，rc 1），x86 DM 门禁同样断言 `dm: vm2 affinity 5,4: Invalid argument`（rc 1）；两者都通过。
- 计数只有抖动（例如 VM2 `io_req 1852 → 1864`、`hsm 2121 → 2133`，blk 注入中断 110 → 115，相对上一片的 RAM 守卫）；本片不碰 virtio 路径。
- 不改 DM、HSM，gate 镜像没有变化。

## 独立审查

PASS。4 个变异都被测到；唯一的 nit 是 spec 里断言数写成了 444 → 453，应为 450 → 453，本次文档提交已改。

## 墙钟

- 08:45 上一片文档提交 `68f65b42` 之后开始：08:49 RED 提交（`4ed2cb03`）；08:51 feat `6bcdac85` 与重放的 test `9a0803e8`；OP-TEE 四个 case 约 08:55 到 08:57；关卡② 到约 09:23；本文档约 09:27。总共约 45 分钟，在 spec 的半天时间盒内。

## 已知缺口

- **reset 重新登记失败后，重复置位不再重试**（已有缺口，接受）：reset 时如果因为没有空位重新登记失败，以前再置位一次会重试，现在不会，只能先清标志再置位，或者 destroy。DM 在 reset 之后从不再发 affinity（`launch.c:272-279`），所以以前的重试只有 `hsm_test` 走得到；reset 时的失败本来就是静默的（`(void)tee_register`）。
- **`main()` 里 `--tee` 的用法检查与解析、arm64 `vm_tee_client()` 没有 host 测试**：只有 QEMU 覆盖，原因见上。
- **RK3588 没有验证**：板上没有刷 OP-TEE（由用户决定）。
