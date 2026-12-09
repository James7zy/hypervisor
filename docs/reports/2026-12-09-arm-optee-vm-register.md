# 切片报告：OP-TEE 中介层第 2a 片（登记 Service VM）与 GIC 自检修正

> 2026-12-09。来源：路线图 HV-010/ARM-b（Jira HV-34）。设计见 [spec](../superpowers/specs/2026-12-09-arm-optee-vm-register.md)。

## 选题（架构师裁定）

串口权限未到，RK3588 上板（HV-89）暂停；转做 HV-34。用本机 TF-A + OP-TEE（开虚拟化）环境发现：未登记的客户端每个调用都被 OP-TEE 回
`ENOTAVAIL`，第 1 片放行的调用在真实 OP-TEE 下没有一个有效——登记是参数翻译（2b）的前提，先单独做。

同一次运行里，RK3588 片新加的 GIC 自检在 QEMU `secure=on` 下停机：有 EL3 固件时 `IGROUPR` 对非安全侧读为 0，按它判断必然误停，
上板第一次启动就会停在这里。这次在本机发现，没有浪费一次上板。

## 提交

| commit | 内容 |
|---|---|
| `128a22e` | `[arch][fix] gic`：自检改读使能位；QEMU 的 kick SGI 15 → 7（TF-A 下 15 是安全 SGI，kick 会丢） |
| `4ded675` | `[arch][feat] optee`：转发回调改收客户端号；`optee_vm_created`；`vm_arch_create` 登记 Service VM |
| `955d2c3` | `[tests][test] optee`：客户端号与 `VM_CREATED` 的 host 断言；`tee` guest 接受真实 OP-TEE 回答、拒绝 `ENOTAVAIL`；各板 kick SGI < 8 |
| 文档提交 | spec、本报告、debug 记录、`arch-hook-contract.md` 与 RK3588 spec 的更正 |

## 验证

| 项 | 结果 |
|---|---|
| 真实 OP-TEE（QEMU `secure=on`，TF-A v2.12 + OP-TEE 4.4.0 `CFG_NS_VIRTUALIZATION=y`） | `[hv] optee: VM0 registered`；`GET_OS_UUID` 回 `0x486178e0`、能力交换 OK；4 个 pCPU 过 GIC 自检；`tee` guest 全部通过 |
| 变异：去掉登记 | 同一环境两条转发检查 `CHECK FAILED` |
| host | `optee_med_test` 163 条断言；`stage2_build` 四种板级构建都断言 kick SGI < 8 |
| 门禁（树同 `955d2c3`） | host-test、`make test`（52 组 ALL PASS）、`make test-linux`、x86 SVM、VMX、RK3588 构建全部 rc=0 |

## 架构师评审（关卡②）

approve，无 Major；2 条 Medium（过时文档、门禁覆盖不到登记）与 5 条 minor，处理见 spec「关卡②」。评审核实 OP-TEE 4.4.0 的
`virt_guest_created` 不查重——重复登记会泄漏分区内存，本片的“只登记一次”论证因此写进 spec。

## 已知缺口

- 登记的正向验证只在本机 OP-TEE 环境，不在门禁（2b 时接成可选门禁）。
- RK3588 板上：GIC 自检修正与 `VM_CREATED` 对原厂 OP-TEE 3.13 的反应都等上板验证（串口权限）。
- 2b：`CALL_WITH_ARG` / RPC 影子参数页翻译。
