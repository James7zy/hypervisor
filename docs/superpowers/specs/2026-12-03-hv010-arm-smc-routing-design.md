# HV-010：guest SMC 按功能号路由，与 TEE 共存

**状态**：实现完成，gate 全部通过（2026-12-03），待关卡② 审查。
**Linear**：H-117。**架构覆盖**：仅 ARM（`arch/arm64`）。`smc` 和 SMCCC 是 ARM 的东西，AMD/Intel 没有对应物，不另开子票。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口，不顺延。
**风险等级**：R2（异常处理、PSCI 路径、EL2 向固件发调用）。

## 现状（`git grep` 与 QEMU 源码核实，RED 实测）

- `HCR_EL2_GUEST_BASE` 带 `TSC`（`arch/sysreg.h`），guest 的 `smc` 陷入 EC 0x17，`handle_smc` 一律回 `SMCCC_NOT_SUPPORTED`（ADR-0017）。
- `vm.c`、`tests/svm/cases/traps.c`、`handle_smc` 的注释都说“QEMU 没有 EL3 时把 TSC 当 RES0，guest 的 smc 在 EL1 就 UNDEF，到不了 EL2”。**对本仓库的 QEMU 配置不成立**：
  - `-machine virt,virtualization=on`、不开 `secure`：QEMU 9.2.4 的 PSCI conduit 是 SMC（`hw/arm/virt.c`）；
  - conduit 是 SMC 时 `hcr_write` 保留 `TSC` 可写（`target/arm/helper.c`）；
  - `pre_smc` 在 EL1 且 `TSC=1` 时陷入 EL2（`target/arm/tcg/op_helper.c`）。
- **RED 实测**：`psci` 用例改成先走 `smc`，在未改动的 hypervisor 上跑：10 秒内 `[hv] SMC trapped` 打印了 159884 次，第一条是 `func_id=0x84000000`，之后都是 `0xffff…`。说明 smc 确实陷入了，但 **`handle_smc` 没有把 ELR 推过 smc 指令**：陷入的 smc 报告的 ELR 指向指令本身（这一点和 HVC 不同；Xen `do_trap_smc` 的 `advance_pc`、KVM 的 `kvm_incr_pc` 都要推进），guest 会一直重执行同一条 smc。这个潜在 bug 从 M11 前置 A 就在，只是之前没有用例覆盖。
- **EL2 发出的 smc 在 QEMU 上不会 UNDEF**：conduit 是 SMC 时，`arm_is_psci_call` 对每一条 smc 都返回 true，`arm_handle_psci_call` 对非 PSCI 的功能号回 `NOT_SUPPORTED`（`target/arm/tcg/psci.c`）。hypervisor 自己已经在 EL2 用 smc 发 `CPU_ON`、`SYSTEM_OFF`（`cpu/psci.c`）。所以派单时的前提“QEMU 上转发路径没法执行”不成立：转发这条腿可以对着 QEMU 的 PSCI 模型真正跑起来，只是对方不是 TEE。
- `vm_is_service()`（`common/vm/vm.c`，`id == 0`）已经存在，hypercall 和 MMIO 都用它来判断 Service VM。
- DM 给 VM2 生成的设备树里 psci 的 `method` 写死为 `"hvc"`（`devicemodel/arch/arm64/fdt.c`）；`guest/qemu_virt.dts` 也是 `hvc`。

## 决定

### 1. 路由表（`arch/arm64/vmexit/smc_route.c`，不含汇编，host 可测）

按 SMCCC（ARM DEN 0028）功能号的 OEN（bits[29:24]）和 bit31（fast / yielding）决定去向：

| 功能号 | OEN | 路由 | 理由 |
|---|---|---|---|
| fast `0x80……` | 0 Arm Architecture | LOCAL | `SMCCC_VERSION`、`ARCH_FEATURES`、`WORKAROUND_*`，和 hvc 的回答一致 |
| fast `0x84`/`0xC4……` | 4 Standard Secure | LOCAL | PSCI 一律留在 hypervisor：guest 不能绕过 hypervisor 让 CPU 或整机上下电（`SYSTEM_OFF`、`CPU_ON`、`SYSTEM_RESET`……）。同一 OEN 里的 FF-A、TRNG、SDEI 也在本地，回 `NOT_SUPPORTED` |
| fast `0x85……` | 5 Standard Hypervisor | LOCAL | hvc 已有的回答（`NOT_SUPPORTED`） |
| fast `0x86……` | 6 Vendor Hypervisor | LOCAL | hypercall ABI 与 Call UID。SMCCC 允许 hypervisor 服务走任一种 conduit，调用者身份仍取 `current_vcpu()->owner`，权限与 hvc 相同 |
| fast `0x81`/`0x82`/`0x83……` | 1 CPU、2 SiP、3 OEM | DENY | SiP 在厂商 TF-A 里管时钟、DDR、安全内存划分，放行会破坏隔离；要放必须逐个功能号审过 RK3588 的 TF-A（见“不做”） |
| fast，OEN 7–47 | 保留 | DENY | |
| OEN 48–49 / 50–63，fast 或 yielding | Trusted Application / Trusted OS | 能转发时 FORWARD，否则 DENY | 唯一一类会到达固件的调用 |
| yielding，OEN < 48 | — | DENY | SMCCC 里 yielding 调用只属于 TEE |

LOCAL 就是 hvc conduit 的处理函数 `handle_hvc`，不另写一套。DENY 和以前一样：回 `SMCCC_NOT_SUPPORTED`，并打印 `[hv] SMC func_id=0x… denied`。

### 2. 谁能转发：Service VM，且板子的 smc 能到达固件

`smc_route(fid, vm_may_forward, smc_firmware)`：
- `vm_may_forward = vm_is_service(owner)`。不加新的 per-VM 配置字段：ACRN 模型里只有 Service VM 有资格碰平台固件，User VM（包括 DM 拉起的 VM）的 TEE 调用一律 DENY。
- `smc_firmware = BOARD_SMC_FIRMWARE`：每块板子在 `board.h` 里写明（`vmexit.c` 直接读，不提供默认值，新板子漏写就编不过）。
  - 含义是“EL2 发出的 smc 有固件接”。没用派单建议的 `BOARD_HAS_EL3` 这个名字，因为 QEMU virt 恰好是“没有 EL3，但有固件接 smc”。
  - **qemu_virt = 1**：QEMU 的 PSCI 模型接住 smc，对 TEE 功能号回 `NOT_SUPPORTED`。guest 看到的结果和以前完全一样，而转发这条腿每次跑 `make test` 都会真正执行。
  - RK3588（板级目录还是空的）上板时应写 1（TF-A）。没有 EL3 固件、EL2 也没有 smc conduit 的板子写 0，这时 TEE 调用回到 DENY，和改动前完全一样。

### 3. 转发时交给固件的寄存器（`vmexit.c` `smc_forward`）

- **传出去**：
  - x0 是参与路由判断的那个 32 位功能号，高 32 位清零：路由判断用的值和真正交给固件的值是同一个；
  - x1–x7 按 guest 写入的值传；
  - 唯一的例外是 w7[15:0]，即 SMCCC 的 Client ID，由 hypervisor 写成调用者的 `vm id + 1`。0 留给 hypervisor 自己，这是 Xen OP-TEE mediator 的做法。guest 不能冒充别的客户端，和 hypercall ABI 的 E2 规则相同。
- **带回来**：只有 x0–x3（SMCCC v1.1 的返回寄存器；x4–x7 按约定由被调用方保留，guest 那里本来就是自己的值）。guest 的 x8 及以上从不离开它自己的寄存器帧。
- **x8–x17** 在内联汇编里声明为 clobber：SMCCC v1.0 的固件可能破坏它们，这是保护 EL2 自己，跟 guest 无关。
- **ELR**：路由之前先把 ELR 加 4（见“现状”里的 bug）。必须在走 LOCAL 之前做，因为 `HC_GUEST_DONE` 不返回。

### 4. ADR-0017 的“绝不到 EL3”

改成：guest 的 smc 只有 Trusted OS / Trusted Application 调用、只从 Service VM、只在声明了 `BOARD_SMC_FIRMWARE` 的板子上才会到达固件，其余一律留在 EL2。PSCI 永远不转发。修订写在 ADR-0017 的状态区。

### 5. DM 设备树的 psci `method`：保持 `"hvc"`

smc 和 hvc 对 PSCI 的回答现在一致，但 `hvc` 明确表示被调用的是 hypervisor。而且 DM 拉起的都是 User VM，它们的 smc 本来就到不了固件，换成 smc 没有任何收益。`fdt.c` 的注释改成新的说法，代码不变。

### GoF 对照

- **采用**：按 OEN 查表定去向，相当于简化版的 Chain of Responsibility / Strategy。实现方式与 HV-009 的 `id_filter.c` 一样：常量表加一个纯函数。LOCAL 直接复用 `handle_hvc`（PSCI 和 SMCCC 的分发器），不复制。
- **放弃**：
  - 每个 OEN 一个 handler 的函数指针表：真正分出去的只有三种结果，函数指针只会多一层间接；
  - Xen 式的 TEE mediator（Proxy）：属于“TEE 本身”，派单明确不做。

## 不做（已知缺口）

- **OP-TEE 的共享内存**：`CALL_WITH_ARG` 等调用传的是物理地址，guest 却交出 IPA。QEMU 的 Service VM 的 IPA 不等于 PA，所以除了不带内存参数的 fast call，真实的 OP-TEE 调用在非 1:1 映射的 Service VM 上没法工作。另外，Service VM 可以让 OP-TEE 把任意非安全 PA 当作共享内存（包括 hypervisor 自己的内存），所以放行 TEE 等于把 Service VM 在这一点上放进 TCB。上板时二选一：Service VM 走 1:1 映射并接受这个 TCB，或者写 OP-TEE mediator（Xen `arch/arm/tee/optee.c`）。这件事要架构师在 RK3588 bring-up 时决定。
- **SiP 白名单**：RK3588 上 Service VM 的 Linux 可能需要 Rockchip 的 SiP 调用（DDR 调频等），上板时按功能号逐个审，不整段放行。
- **FF-A 代理**（pKVM 的做法）、OP-TEE 虚拟化（`VM_CREATED` / `VM_DESTROYED`）。
- **`smc #imm` 的 imm 不为 0**：Xen 会注入 UNDEF；这里当作 `#0` 处理，因为本仓库还没有注入 UNDEF 的路径。
- **AArch32 guest 的 SMC32 陷入（EC 0x13）**：guest 只有 AArch64（`HCR_EL2.RW=1`）。
- **SMCCC v1.2 用 x4–x17 返回结果**：只带回 x0–x3。

## 验证

- **host 测试 `smc_route_test`**（`make host-test`）：功能号 × VM × 板级能力，三个维度全部组合。
  - 覆盖：PSCI（含 `SYSTEM_OFF`、`CPU_ON` SMC64）、Arm Arch、FF-A 号、Vendor Hypervisor 在任何组合下都是 LOCAL；CPU、SiP、OEM、保留段以及非 TEE 的 yielding 调用在任何组合下都是 DENY；TA/TOS 的 fast 与 yielding（含 OP-TEE 的 `0x32000004`、`0xBF00FF01`）只有两个条件都满足时才是 FORWARD；最后把 64 个 OEN 逐个检查一遍。
  - 变异：去掉 board 条件、去掉 VM 条件、PSCI 改为 DENY、去掉 yielding 检查、SiP 改为 LOCAL、TEE 下界改成 47 或 49、OEN 掩码改成 5 位。每一种都必须让测试失败。
- **QEMU，扩展已有场景，不新增场景**（`make test` 仍是 36 个）：
  - `test-qemu-psci`，VM0 即 Service VM：
    - 用 `smc` 发 `PSCI_VERSION`（结果必须与 hvc 相同且不是 `NOT_SUPPORTED`）、`SMCCC_VERSION`（1.1）、`PSCI_FEATURES(CPU_SUSPEND)`（0）；
    - SiP、OEM、TOS fast、TOS yielding 四个号都回 `NOT_SUPPORTED`；
    - 输出里必须有 SiP 和 OEM 的 `denied` 行；forbid 文件规定不得出现 TOS 两个号的 `denied` 行（它们被转发给了 QEMU 的固件），也不得出现 `CHECK FAILED`。
  - `test-qemu-dual`，VM1 不是 Service VM：它的 TOS smc 回 `NOT_SUPPORTED`，并且必须出现 `[hv] SMC func_id=0xb2000000 denied`。
  - 变异：
    - 不推进 ELR；
    - LOCAL 改成回 `NOT_SUPPORTED`；
    - `vm_is_service` 换成恒真；
    - `vm_is_service` 换成恒假；
    - `BOARD_SMC_FIRMWARE` 改成 0；
    - 转发后不写回 x0。

    每一种都必须让 psci 或 dual 场景失败。
- **固定 gate**：`make host-test`、`make test`（4 项静态检查 + 36 个 QEMU 场景）、`make test-linux`。没有改通用代码（`fdt.c` 只改了注释），不跑 `make test-x86`。

## 结果

| 检查 | 结果 |
|---|---|
| RED：未改动的 hypervisor 跑新 `psci` 用例 | 失败：smc 陷入后 ELR 不推进，`[hv] SMC trapped` 在 10 秒内打印 159884 次 |
| `make host-test` | 通过（exit 0）；`smc_route PASS (168 assertions)` |
| host 变异 M1–M8 | 8 个全部被抓到（测试 exit 1） |
| QEMU 变异 Q1–Q6 | 6 个全部被抓到。Q1 两个场景都失败；Q2、Q4、Q5、Q6 是 psci 失败；Q3 是 dual 失败 |
| `make test`（4 项静态检查 + 36 个 QEMU 场景） | 通过（exit 0）。`pause-fault` 的 `quiescence FAIL` 是该场景有意设置的反向判据 |
| `make test-linux` | 通过（exit 0，`Linux XVM PASS`，镜像 sha256 校验通过）；整段输出没有 `SMC func_id` 行，说明 Linux 不走 smc |

**未验证，需要 RK3588 + TF-A（+ OP-TEE）**：真实 TEE 对转发调用的回答；SMCCC v1.0 固件破坏 x8–x17 时 clobber 声明是否足够；Client ID 在启用虚拟化的 OP-TEE 上的效果。QEMU 证明的只是：转发这条腿的寄存器搬运、EL2 发出 smc、返回 guest 这一整圈能走通，路由结果与预期一致。
