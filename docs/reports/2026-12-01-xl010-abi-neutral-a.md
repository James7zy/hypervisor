# XL-010 片 A：调用号、中断线与所有权表去 ARM 语义 —— 切片报告

> 日期：2026-12-01。Linear [H-207](https://linear.app/jamestam/issue/H-207)（批次 HSM-Core）。设计见
> [ADR-0034](../adr/0034-arch-neutral-hypercall-abi.md)，原理见 [devlog](../devlog/2026-12-01-xl010-abi-neutral-a.md)。
> 片 B（内存属性 R/W/X + memtype）随后。

## 交付

| commit | 内容 |
|---|---|
| `d836418` | host：调用号断言、`test_irqline`（低/高/脉冲、首个电平驱动者认领、退役号与 MSI 号 ENOSYS、版本 0.5）、`virq_test` 电平认领、`irq_owner_test` 改名、边界规则加 SMCCC 用例；irqinj 改走 IRQLINE 并检查退役号；`hsm_test irqline` 子命令与 Linux gate 步骤；`tests/linux-gate.sha256` 第 2 行（initramfs 重建） |
| `de9bd55` | 通用头只剩 `HC_NR`；arm64 陷入按 `0x8700xxxx` 取调用号；`hc_vm_irqline`、`hc_irq_owner_query`；`virq_set_level` 首次使用认领电平线；`intid_owner` → `irq_owner`；边界脚本删 XL-010 豁免、加 SMCCC；HSM 的调用号移进内部头 `hsm_hc.h`，ioctl 改为 `SET_IRQLINE` / `IRQ_OWNER`；ABI 0.5 |

## 验证

- RED（测试提交，旧实现）：irqinj `FAIL inject rc`（IRQLINE 号不存在）；host 构建失败（改名后的模块不存在）。
- GREEN（`de9bd55`，`build/test-*` 清空后从零构建）：`make host-test` 全绿；`make test` 30 个 ALL PASS + arch boundary PASS，唯一 FAIL 是 `test-qemu-pause-fault` 的受控红（预期）；`make test-linux` 连跑 3 次均 `Linux XVM PASS`（含新的 `hsm_test 0 irqline`）。
- Linux gate 镜像：initramfs 用新 `hsm.ko` / `hsm_test` 重建，sha256 `f062b764…`，旧镜像备份在会话 scratchpad。

## 关卡②（`REVIEW.md`，风险 R2：HVC 陷入解码、vGIC 注入语义、virq 认领并发）

审查范围 base `5f00dec` / head `7d5d473`，结论 changes requested；处理后复跑 gate：

1. **major M1** arm64 没有任何地方调用 `virq_eoi`，DM 拉高的电平线在 guest EOI 后不会再投递（HIGH 等于上升沿），
   而 DM 得到 `HC_OK`。**架构师裁定：记为已知缺口，不在本片修**——ABI 语义正确，修复全在 arm64 内部，
   不影响 v1 冻结；本片之前没有电平软件源，范围锁不追加。代码 `hc_vm_irqline` 处加 `ponytail:` 注释，ADR-0034
   写明，后续票 H-243（HV-Extended，触发条件：第一个使用电平线的 DM 设备；arm64 virtio-mmio 是边沿）。
2. minor：`0x8701xxxx`–`0x87FFxxxx` 由 ENOSYS 变为 `SMCCC_NOT_SUPPORTED`（写进 ADR）；`virq_set_level`
   的永久认领引用 `virq_pulse` 的 ponytail；边界规则补 SMCCC 回归用例；删除未用的 `HC_ARM_FID`；
   `hypercall_test` 的未知号改用调用号 `0xFF00`；irqinj 与 Makefile 注释不再提退役调用。

3. **gate 自查发现**：第一次全量 `make test`（`9cae267`）红在 `test-qemu-hcall` / `-xvm2`——SVM 场景
   `hcall.c` 与 `expect/hcall.txt` 仍断言版本 0.4。版本号的所有断言点漏改了一处（host 测试与 Linux gate
   都改了）。已修并压进测试提交，重跑全量 gate。
4. **gate 自查发现（第二次，2-strike 护栏的第 2 次修复）**：改了 `hcall.c` 后它被重新编译，红得更彻底——
   所有裸金属测试 guest 直接用 `<hypercall.h>` 的 `HC_*` 作 HVC 的 x0，通用头改成裸调用号后它们发出
   `0x100` 之类的号，被 EL2 当成未知 HVC。第一次全量 gate 大部分场景“通过”是因为 **SVM 二进制没有
   依赖 `hypercall.h`、没被重编**（陈旧产物）。修复：`svm_lib.h` 加 `SVM_HC(nr)`（arm64 线上编码），
   35 处调用改用它；三条 SVM 构建规则加上 `hypervisor/include/hypercall.h` 依赖；最终 gate 前清空
   `build/test-*` 从零构建。教训：改 ABI 头时必须确认所有 guest 侧产物会重编。

5. **增量复审**（树 `7d5d473..25e2b05`，R1，无 blocking/major）：xvm / xvm2 的 guest 构建规则也缺
   `hypercall.h` 依赖。已补（只改 Makefile 前置条件，`make -n` 确认改头后两者重编）。全量 gate 跑在
   `25e2b05` 的从零构建上；最终提交 `de9bd55` 与它只差这两行前置条件，产物逐字节相同，不再重跑。

## 已知缺口

- 上述 M1（H-243）。
- MSI 号只保留，没有架构实现（ADR-0034）。
- 片 B：`HC_VM_MEM_REGION` 的 R/W/X + memtype。

## 度量

派发 subagent 2 次（关卡② 审查 + 修复后增量复审）；打回 1 次（changes requested → 1 条 major 记缺口 + 5 条 minor 修复）；Linux gate 3/3；gate 修复 2 次（第 2 次通过，未触发 2-strike 停止）。
