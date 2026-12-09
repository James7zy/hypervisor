# ARM OP-TEE 中介层 · 第 2a 片：向 OP-TEE 登记 Service VM

> 2026-12-09。**来源**：路线图 HV-010/ARM-b（Jira HV-34）第 2 片的前半。**风险**：R2（只新增一个 hypervisor 自己发出的 fast call，
> 不放宽 guest 能到 EL3 的调用集合）；顺带修一个上板前发现的 GIC 自检错误（R2）。**时间盒**：半个工作日。

## 选题与切分（架构师裁定）

第 1 片 spec 把“参数翻译 + `VM_CREATED`/`VM_DESTROYED`”合成第 2 片。用本机 QEMU `secure=on` + TF-A + OP-TEE（`CFG_NS_VIRTUALIZATION=y`）
复核：开虚拟化的 OP-TEE 对未登记的客户端，**每个**调用都回 `ENOTAVAIL`（`thread_handle_fast_smc` 里 `virt_set_guest` 失败），
所以今天 Service VM 连第 1 片放行的 `CALLS_UID` 都拿不到真实回答。登记是参数翻译的前提，且自成一个可验证的结果，先单独做（2a）；
`CALL_WITH_ARG` / RPC 的影子参数页翻译是 2b，范围不变。

## 现状（读代码核实）

- `smc_forward(x, vm_id)` 在 w7[15:0] 写 `vm_id + 1`；hypervisor 自己无法以客户端 0（OP-TEE 的 `HYP_CLNT_ID`）发调用。
- OP-TEE 4.4.0 `entry_fast.c`：`VM_CREATED`（`0xB200000D`）要求 a7 = 0、a1 = 新客户端号；`virt_guest_created` **不查重**，
  同一号登记两次会建第二个分区、泄漏它的内存——所以登记必须恰好一次，重新创建前要先 `VM_DESTROYED`。
- 只有 Service VM 的 Trusted OS 调用会转发（`smc_route`：Service VM 且 `BOARD_SMC_FIRMWARE`）。VM0 没有 `boot_len`，
  `vm_restart` 不会重建它，`hc_vm_create` 也不能以自己为目标，所以 `vm_arch_create` 对它只跑一次。

## 决定

- **D1 客户端号由中介层决定**：`optee_fwd_fn` 改为 `(x, u16 client)`，`smc_forward` 只把 `client` 写进 w7[15:0]；
  `OPTEE_CLIENT(vm_id) = vm_id + 1` 这条 OP-TEE 约定移到 `optee_med.c`。这样 hypervisor 的调用能以客户端 0 发出，guest 仍选不了自己的号。
- **D2 `optee_vm_created(vm_id, fwd)`**：x1 = 客户端号，其余清零，以客户端 0 转发，返回 x0。`vm_arch_create` 在全部步骤成功后、
  对会转发 TEE 调用的 VM（与 `smc_route` 同一条件）调用一次：OK 打印 `[hv] optee: VM<n> registered`，`ENOTAVAIL` 打印 `no room`，
  其他回答（不开虚拟化的 OP-TEE、QEMU 无 Trusted OS 时的 NOT_SUPPORTED）不打印——那里本来不需要登记。
- **D3 不发 `VM_DESTROYED`**：唯一登记的 Service VM 从不被重建，它停下就是最终状态（`SYSTEM_RESET` 只停 VM0，最后一个 VM
  停下时整机断电），所以不会重复登记。
  其他 VM 将来能用 TEE 时，`vm_arch_destroy` 要配上 `VM_DESTROYED`（写进 2b 之后的票，不在本片）。
- **D4 GIC 自检改读使能位（修 RK3588 片的 D9）**：在 QEMU `secure=on` 下第一次跑，`gic_rdist_check` 在 pCPU0 停机。
  GICD_CTLR.DS = 0（有 EL3 固件时）`GICR_IGROUPR0` 对非安全访问 RAZ/WI，所以“IGROUPR 位为 0 即被安全侧占用”恒成立，
  上板第一次启动必然误停。改为写使能后读回 `GICR_ISENABLER0` 的 kick 位：安全中断的使能位对非安全访问同样 RAZ/WI，非安全的读回为 1。
- **D5 QEMU 的 kick SGI 也改为 7**：TF-A 的 QEMU 平台把 SGI 8–15 设为安全，SGI 15 在 `secure=on` 下同样会丢 kick。
  kick SGI 只在物理 GIC 上用，guest 看到的是虚拟 SGI，不受影响。`BOARD_KICK_SGI < 8` 的断言从 RK3588 专用部分移到 `stage2_build` 的
  所有板级构建。

### 设计模式对照

沿用第 1 片的回调注入（Strategy 最小形态）：转发动作仍作为 `optee_fwd_fn` 传入，`optee_vm_created` 与 `optee_mediate` 同样 asm-free、
host 可测；没有为“登记”另造 TEE 生命周期接口（只有 OP-TEE 一种 TEE，只有 Service VM 一个客户端）。

## 验收

- host：`optee_med_test` 断言 guest 调用以客户端 `vm_id + 1` 转发、`VM_CREATED` 以客户端 0 发出且 x1 = `vm_id + 1`、x2–x7 为 0、返回值透传；
  `stage2_build` 各板级断言 kick SGI 在 0–7。
- QEMU（`make test`）：`test-qemu-tee` 的 guest 对转发调用接受“QEMU 的 NOT_SUPPORTED 或 OP-TEE 的真实回答”（OS UUID 首字
  `0x486178e0`、能力交换 OK），`ENOTAVAIL` 失败；期望文件不变。
- 真实 OP-TEE（本机 `hv-artifacts/optee/`，不进门禁）：同一个 `svm-tee.bin` 在 TF-A v2.12 + OP-TEE 4.4.0 下全部通过，日志有
  `[hv] optee: VM0 registered`、四个 pCPU 都过 GIC 自检；去掉登记的变异下两条转发检查失败（`CHECK FAILED`）。
- 门禁：`make host-test`、`make test`、`make test-linux`、x86 SVM / VMX、RK3588 构建。

## 关卡②

独立评审（只读 subagent，REVIEW.md）：**approve**，无 Major。核实了 DS=0 下 IGROUPR 与安全中断 ISENABLER 位对非安全侧 RAZ/WI、
写后立即读回可靠（同一 Device 寄存器，RWP 只管清使能）、DS=1 时读回仍表示 Group 1 NS、TF-A 的 QEMU 平台只把 SGI 8–15 设为安全；
SGI 7 与 guest 的虚拟 SGI（含 xvm 用的 5/6/7）不冲突；`VM_CREATED` 的 x7 全宽为 0；VM0 只创建一次且早于第一条 guest 指令；
guest 选不了客户端 0 或别人的号。处理：

| 项 | 问题 | 处理 |
|---|---|---|
| Md1 | `arch-hook-contract.md` 仍写 SGI 15 | 改为 `BOARD_KICK_SGI`（7） |
| Md2 | `make test` 抓不到调用点被删或条件写错（普通 QEMU 回 NOT_SUPPORTED，不打印） | 接受，列入已知缺口（下节） |
| m3 | spec 误称重复登记回 ENOTAVAIL | 改正（现状一节） |
| m4 | “复位即整机复位”与代码不符 | 改为“VM0 从不重建”（D3）；提交说明同步改 |
| m5 | `vm.c` 用相对路径包含 `../vmexit/optee_med.h`；asm 的 `smc_forward` 声明在 asm-free 模块的头里 | 接受：唯一调用者，挪头文件只为一行声明不值；记在这里 |
| m6 | debug 文档缺日期前缀 | 改名 |
| m7 | `OPTEE_CLIENT` 截成 u16，vm_id 0xFFFF 会变成 0 | 不可达（只有 VM0 转发），不加代码 |

## 已知缺口

- 登记只在本机 OP-TEE 环境里被正向验证，门禁里没有：误删调用或改错条件 `make test` 仍是绿的。2b 片的参数翻译需要真实 OP-TEE
  做正向验收，届时一并把这个环境接成可选门禁。
- RK3588 原厂 BL31 / OP-TEE 3.13 对 `VM_CREATED` 的回答未上板验证（预期按未知函数回，不打印）。

## 不做

`CALL_WITH_ARG` / RPC 的参数翻译（2b）；`VM_DESTROYED`（D3）；Service VM 以外的 TEE 客户端；把 OP-TEE 环境做成门禁（第三方构建只在本机）。
