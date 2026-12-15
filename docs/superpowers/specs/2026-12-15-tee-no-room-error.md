# OP-TEE 没有 guest 位时给出独立的错误码，不再和 pCPU 冲突共用 EBUSY

日期：2026-12-15｜Jira：HV-34（ARM，QEMU）｜时间盒：半天

## 为什么

[DM TEE 客户端报告](../../reports/2026-12-15-dm-tee-client.md)的已知缺口之一是 **`EBUSY` 有歧义**：

- `vm_arch_tee()` 在 OP-TEE 回 `ENOTAVAIL`（没有空的 guest 位）时返回 `VM_LC_EBUSY`。
- `vm_set_affinity` 在 pCPU 被 Service VM 或 real-time VM 占用时，也返回 `VM_LC_EBUSY`。

两者最后都变成 `HC_EBUSY`，DM 区分不了，只能说"设置亲和性失败"。用户分不清该换 pCPU，还是该先停掉另一个 TEE 客户端。flash-g2 固件只有 2 个 guest 位（Service VM 已经占了一个），所以"没有空位"是实际会碰到的情况。

## 做（候选，RED 审计后定）

1. 新增 `HC_ENOSPC`（-6），对应的 lifecycle 码 `VM_LC_ENOSPC`。`vm_arch_tee` 遇到 `ENOTAVAIL` 时返回它，hypercall 层把它翻成 `HC_ENOSPC`。
2. HSM 和 DM 把它映射成 `-ENOSPC`。DM 的 `--tee` 失败消息要能区分"OP-TEE 没有空的 guest 位"和"pCPU 冲突"。
3. ABI 加一个小版本号：ADR-0035 记一条 1.14，只是新增错误码，旧调用方看到的仍然是一个负数错误。
4. x86 桩：`vm_arch_tee` 的 x86 版本不会返回它，不用改。

## 不做

- OP-TEE 的 guest 位数量本身（固件配置）。
- 其他 `EBUSY` 的细分。

## 验收

1. **host 测试（RED 先写）**：
    - 假的 OP-TEE 回 ENOTAVAIL：亲和性超级调用返回 `HC_ENOSPC`。pCPU 冲突时仍是 `HC_EBUSY`。
    - 拒绝时不提交任何东西（affinity、RT、PMU、TEE 都保持原样）。
    - HSM 和 DM 的映射：DM 打出可区分的消息，并且销毁 VM。
2. **QEMU**：`optee-check.sh` 加一个 case，或者扩展 dm_tee（RED 选更小的那个）。用 flash-g2（2 个位）让第三个 TEE 客户端登记失败，断言 DM 的消息说的是"没有空位"，并且 OP-TEE 的分区数没有泄漏。
3. **全量关卡②**：HSM 或 DM 变了就换 gate 镜像，并重新 pin。

## 模式

不新增结构。沿用已有的"lifecycle 码 → hypercall 码 → errno"三段映射，多加一个码。

## RED 之后补定

RED 改了 hypercall_test（408 条断言）、vm_lifecycle_test（508 条）、vmmapi_test（127 条），以及 SVM 的 hcall case。

- **审计**：
    - 要改的只有 arm64 `vm_arch_tee` 一处（ENOTAVAIL → VM_LC_ENOSPC）。
    - `lc_to_hc` 的 default 会把它吞成 HC_EBUSY，所以要为它单加一个 case。
    - HSM 的 `hsm_errno` 要加一个映射，否则旧的 hsm.ko 会把 -6 报成 -EIO。
    - `affinity_check` 的 pCPU 冲突仍然是 EBUSY。`vm_set_affinity` 最后才问 TEE，并且只在 OK 时提交，所以拒绝时不会留下半套状态。
- **定案**：
    - 新增 `HC_ENOSPC -6` / `VM_LC_ENOSPC (-6)`；hypervisor 的 ABI 升到 1.14。
    - HSM 新增 `HV_HSM_HC_ENOSPC` → -ENOSPC。
    - DM 打出 `dm: vmN affinity LIST: no room in OP-TEE for another guest`；EBUSY 仍然打 strerror。
- **HSM ABI minor 不升（仍是 10）**：这与 1.4、1.11–1.13 的先例一致，HSM minor 只跟它自己的 uapi 结构走。ADR 里注明：-ENOSPC 是随 hypervisor 1.14 一起出现的；旧的 HSM 会把它报成 -EIO。
- **ENOTAVAIL 的含义**：OP-TEE 在 `virt_guest_created` 的任何失败上都回它（分配失败、没有空位）。实际上就是"没有空间"，但这是一种解读，OP-TEE 并不保证。
- **QEMU**：
    - 新 case `dm_tee_full`：用 `HV_GUEST=linux_tee_clients` 和 flash-g2，VM0 和 VM1 在启动时占满两个分区，VM2 的每一次登记都失败。
    - 断言：4 次 `no room for VM2`；2 次 DM 消息；secure log 恰好是 `Added guest 1,Added guest 2,`，没有泄漏，也没有重复释放。
    - initramfs-dmtee 要用新的 hsm.ko 重建。
