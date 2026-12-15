# TEE 客户端的复位与撤销：对真 OP-TEE 验证

日期：2026-12-15｜Jira：HV-34（ARM，QEMU）｜时间盒：半天

## 为什么

上一片（`docs/reports/2026-12-15-dm-tee-client.md`）让 DM 启动的 VM 能当 OP-TEE 客户端。审查指出一个 medium 缺口：有两条路径会改 OP-TEE 的 guest 分区，却没有任何测试覆盖。

- **复位后重新登记**：arm64 `vm_arch_reset` 先 `optee_vm_destroyed`，再 `tee_register`。
- **撤销时注销**：`vm_arch_tee(m, false)` 的 off 分支。

host 测试用的是假钩子，只数调用次数。DM 也从不清标志。所以只要有一次回归丢掉了注销，每次复位或撤销都会无声地泄漏一个 OP-TEE 分区。flash-g2 固件只有 2 个 guest 位，第二个客户端会因此登记失败。

## 做

1. **复位**：OP-TEE QEMU case `dm_tee` 加一轮复位。VM2 跑完 xtest 后 `reboot`，DM 走已有的 guest 复位路径（`dm: vm2 reset by the guest`，HSM VM_RESET）。重启后的 VM2 再跑一次 xtest，然后关机。
    - 安全侧日志里，每一轮都要依次看到 `Added guest 3`、`Removing guest 3`（复位）、`Added guest 3`、`Removing guest 3`（销毁）。
    - hypervisor 控制台每轮都要有两次 `registered`。
2. **撤销**：在真 OP-TEE 下验证 off 分支。由 RED 选落点，并写明理由。候选：
    - 一个 SVM case：Service VM 用超级调用 CREATE → SET_AFFINITY(TEE) → SET_AFFINITY(无 TEE) → SET_AFFINITY(TEE) → DESTROY，在 OP-TEE 环境下跑，检查安全侧 Added/Removing 的次数；
    - 或者 Linux 侧的 hsm 小工具。

    撤销之后再置位能成功登记，这一点要能证明分区确实被释放了。固件只有 2 个位，Service VM 已经占掉 1 个。
3. **复用**：沿用现有的 OP-TEE QEMU 环境（`optee-check.sh`）和现有 SVM case 的框架，不新增内核或固件。

## 不做

- 修改 hypervisor 的行为。除非测试暴露出缺陷，那时缺陷修复照常走 GREEN。
- 重复置位时多打一行 `registered` 的问题（已接受）。
- RK3588。

## 验收

- 新的或扩展后的 OP-TEE QEMU case 在 develop 上通过。这是一片"补验证"，测试先行，预期直接 PASS；如果 FAIL，就是找到了真缺陷，转 GREEN 修。
- 全量门禁：只有改到仓库内的测试代码（SVM case、Makefile）时才需要，逐项单独跑。
- 如果 DM 不变，不换 gate 镜像。

## 模式

不引入新结构：复用 `dm_tee` 的 case 脚本和 SVM case 模板（`tee_clients.c`）。

## RED 之后补定

- **结果**：develop 上两条路径都通过（测试提交 f6713ac4，审查修正后 amend 为 2af119c4），没有发现缺陷。不需要 GREEN。
- **复位**：`dm_tee` 每次 DM 运行时，VM2 跑 xtest 后 `reboot -f`，重启后再跑一次 xtest。
    - VM2 靠 `/boot2` 判断自己是第二次启动。这个文件在哪里来：Service VM 看到 `dm: vm2 started` 后，往 ramdisk 文件末尾追加一个含 `/boot2` 的小 cpio；DM 复位时会重新加载 ramdisk，VM2 就能读到它。
    - 不改内核，也不用 virtio-blk（OP-TEE 内核的 virtio-blk 是模块，环境里没有编）。
- **撤销**：落点是 Service VM 里的 `hsm_test`（`affinity 2 3,2tee 3,2 3,2tee`），不写 SVM case。理由：没有哪个 SVM profile 带 post-launched VM，要写就得在 `vm_configs.c` 里新加板级配置，那是 hypervisor 代码。
    - `hsm_test` 的 affinity 规格加了 `tee` 后缀；pCPU 列表读到第一个非数字字符就停。
- **起决定作用的检查**：安全侧日志里 `Added guest 3` / `Removing guest 3` 的顺序必须恰好是 `ARARARARARAR`。
    - spec 原先的前提不成立：第二次置位成功并不能证明分区已经释放，因为 mediator 认为 VM 还是客户端时，会直接回 OK，不去问 OP-TEE。
    - 两个变异（去掉撤销时的注销、去掉复位时的注销）都只被这条顺序检查抓到；registered 计数、返回码和 xtest 在变异下照样通过。
- **新缺口**：`optee-run.sh` 的日志名只按 case 和固件区分，不按槽位。同一个 case 不能并行跑，否则会互相覆盖日志。
