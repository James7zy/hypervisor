# ARM：EL2 的分支预测侧信道防护与 SMCCC ARCH_WORKAROUND

日期：2026-12-26　状态：完成（fix `35c66e04`、test `07fe5dc7`）　Jira：HV-8

## 问题

EL2 的异常向量没有任何分支预测防护。本板的 A76 r4p0 在 Linux 的 Spectre-BHB 受影响表里（循环次数 k=24）。Guest 查询
`SMCCC_ARCH_WORKAROUND_1/2/3` 都得到 NOT_SUPPORTED（ADR-0022 已知缺口），真机上 Guest 内核会认为没有固件缓解。

三个方向要分开看：Guest 训练预测器影响 EL2；一个 VM 影响同一 pCPU 上的另一个 VM；Guest 用户态影响 Guest 内核
（Guest 自己负责，但需要 hypervisor 如实回答）。

## 步骤

1. 确认 A55 r2p0 与 A76 r4p0 各受哪些变种影响，Linux / KVM / Xen 对这两种核怎么做，板上固件支持哪些 ARCH_WORKAROUND。
2. 决定最小范围：EL2 入口的 BHB 清除、vCPU 切换、对 Guest 的回答，分别做不做，开销多少。

不做：没有列入受影响表的核；攻击 PoC。

## 验证

QEMU 不模拟这些行为，能测的是序列是否存在、对 Guest 的回答和性能。RK3588 至多 2 次上电：Linux 回归、
`/sys/devices/system/cpu/vulnerabilities`、退出开销对比。

## 决定

- **D1**：在 Cortex-A76 上，来自 guest 的退出先执行 Arm 的分支历史循环（k=24），做法与 KVM 的加固向量和 Xen 相同。
  - `vectors.S` 用同一个宏生成第二张表 `hv_vectors_bhb`，8 个低 EL 入口全部加循环，当前 EL 的入口不变。
  - head.S 的两条启动路径在设置 VBAR_EL2 的地方，按 MIDR 的 implementer 和 part 为每个 pCPU 选表（宏 `hv_vbar_install`）。
  - 不在列表里的核用原表，没有任何代价。
- **D2**：只列 A76，配一条 `shortcut:` 注释：其他受影响的核没有列入；有带这类核的板子时，按 Linux 的表取 k，把它改成 MIDR 到 k 的表。
- **D3**：对 guest 的 ARCH_WORKAROUND_1/2/3 回答不变；vCPU 之间不做任何事。
- **D4**：使用循环表的 pCPU 启动时打一行 `[hv] pCPUn: guest exits clear the branch history`，其他 pCPU 不打。这一行读的是 VBAR_EL2，所以说的是实际装上的表。

## 核对

- **循环文本**：
  - 与 Linux 的 `__mitigate_spectre_bhb_loop`（assembler.h:830-841：`mov tmp,#k; b . + 4; subs; b.ne; sb`）相同；
  - 与 `sb` 宏没有 FEAT_SB 时的回退 `dsb nsh; isb`（:104-112）相同；
  - 与 Xen `arm64/bpi.S:62-74` 的 `stp x0,x1; mov x0,#24; 循环; sb; ldp x0,x1` 逐条相同。
  - Arm 发布的序列（TF-A 的 `wa_cve_2022_23960_bhb.S`）这次没取到（raw.githubusercontent.com 返回 503），只对照了 Linux 和 Xen。
- **寄存器**：只用 x0、x1，在 SP_EL2 上 `stp`/`ldp` 成对出现，进入原处理函数时它们与异常发生时一致。
  - SP_EL2 在每个低 EL 入口都有效：guest 只经 `vcpu_arch_run_asm` 运行，SP_EL2 是那时的 EL2 栈，原有的 `el1_sync_handler`、`el1_irq_handler_asm` 第一条指令就向它写入。
  - park 入口原来不写栈，现在借用同一块 16 字节。
  - 用 TPIDR_EL2 的栈溢出/守护页恢复在 `panic_vector`，只由当前 EL 的入口进入，两张表中这部分相同，不受影响。
  - 循环不触碰 ELR_EL2 和 SPSR_EL2，也不会自己触发异常。
- **对齐与大小**：
  - 每张表 `.align 11`；
  - 每个入口 `.align 7`，循环入口是 9 条指令，36 字节；
  - 表尾 `.org name + 0x800` 在任何入口超出 128 字节时会让汇编失败。
- **引用向量地址的地方**：
  - head.S 的两处；
  - `tests/svm/serror_hook.h`：原来跳到 `hv_vectors + 0x580`，改为 `VBAR_EL2 + 0x580`，在 A76 上测的也是实际装上的表。
  - 没有别的代码比较或打印 VBAR_EL2。两块板的 linker.lds 收集 `*(.text.vectors)`，两张表都在里面，镜像多 2 KB。
  - small-image 分支不在本切片范围，没有核对。
- **DSSBS**：el2_mmu.c:355 对 SCTLR_EL2 做读-改-写，只置 M/C/I/WXN。基值来自 head.S 的 0x30c50830，bit 44 为 0，因此保持为 0。

## 测试与变异

- RED：`test-qemu-regtrap`（cortex-a76）的期望文件要求 `[hv] pCPU0: guest exits clear the branch history`；`test-qemu-impdef`（cortex-a72）把这一行列为禁止。在 develop 上，A76 场景只缺这一行，失败。
- 不加 objdump 检查：现有的静态检查（check-arch-boundary、check-offsets*）都不反汇编镜像，没有可以放它的地方。
- 变异：
  - 去掉一个槽的循环：**存活**。QEMU 不模拟 BHB，没有场景能发现。
  - 写错 part 号：被 regtrap 场景杀死。
  - x0 不恢复：被 regtrap、ctxsw、glog、pmu 四个 A76 场景杀死；serror 跑在 A72 上，不受影响。

## 最终做法

fix `35c66e04`，test `07fe5dc7`，基于 `e4ee6b26`。分析在 `rk3588-gates/bhb/red/scope.md`，GREEN 与变异在 `bhb/green/`。
来源标记：[读] 读过的本地源码或日志；[网] 只来自网页；[记] 凭记忆，没有对照原文；[估] 估算。

### 两种核受哪些变种影响

| 变种 | A55 r2p0（`0x412fd050`） | A76 r4p0（`0x414fd0b0`） | 来源 |
|---|---|---|---|
| Spectre-v2 | 不受影响：在 `spectre_v2_safe_list` 里 | 不受影响：CSV2 ≥ 1 | [读] Linux 6.12.103 `proton-pack.c`。A76 的 CSV2 是推出来的：板上 VM2 的日志里没有 `Spectre-v2` [读] |
| Spectre-BHB | 不受影响：在 `spectre_bhb_safe_list` 里 | **受影响，循环 k=24**（`spectre_bhb_k24_list`，A76 所有版本） | [读] `proton-pack.c`；TF-A TFV-9（CVE-2022-23960）的受影响表里有 A76 [网] |
| Spectre-v4（SSB） | 不受影响：在 `spectre_v4_safe_list` 里 | 受影响，有 SSBS，硬件缓解 | [读] `proton-pack.c`；板上日志 `detected: Speculative Store Bypassing Safe (SSBS)`、`[vm2] detected: Spectre-v4` |
| v3a | 不受影响 | 不受影响（列表里只有 A57、A72） | [读] `proton-pack.c` |

板上只读到了 MIDR；ECBHB、ClearBHB 没有实测 [记：A76 没有这两项]。

### EL2 暴露了什么，为什么值得做

- 修改前 EL2 的低 EL 向量入口直接跳到处理函数，保存寄存器之前没有间接跳转，但之后每次退出都会经过按 EC 的 switch 跳转表，
  还有 hypercall 与 PSCI 的分派、MMIO 处理函数的间接调用 [读：objdump]。入口到这些间接跳转之间执行的已跳转分支不保证超过 24 条，
  不能指望 EL2 自己的代码冲掉 guest 留下的分支历史。
- EL2 的 .bss 里有**所有 VM 的 vCPU 上下文**（GPR、EL1 系统寄存器、FP/SIMD 寄存器、vGIC 状态）。能读 EL2 内存的 BHB 小工具
  就能读到别的 VM 的寄存器 [读]。
- **严重程度**：理论风险。没有演示过，也没写利用代码；要利用还得在 EL2 代码里找到合适的小工具。做它是因为代价小、Linux / KVM / Xen
  都这样做。

### 修复（`35c66e04`）

- `vectors.S` 用同一个宏生成两张表 `hv_vectors` 与 `hv_vectors_bhb`；后者的 8 个低 EL 入口先执行 `stp x0, x1` → `mov x0, #24` →
  24 次已跳转分支 → `dsb nsh; isb`（A76 没有 FEAT_SB，按 Linux `sb` 宏的回退写法）→ `ldp x0, x1`，再跳原处理函数。当前 EL 的入口两张表相同。
  表尾 `.org` 保证没有入口超过 128 字节。
- head.S 两条启动路径设置 VBAR_EL2 时按 MIDR 的 implementer 与 part 选表（`hv_vbar_install`），只列 A76，配一条 `shortcut:` 注释。
  其他核用原表，没有任何代价。
- 使用循环表的 pCPU 启动时打一行 `[hv] pCPUn: guest exits clear the branch history`，读的是 VBAR_EL2，说的是实际装上的表。
- **循环文本的核对**：Arm 自己发布的序列（TF-A 的 `wa_cve_2022_23960_bhb.S`）没取到（raw.githubusercontent.com 返回 503）。
  这段文本只对照了 Linux 的 `__mitigate_spectre_bhb_loop` 与 `sb` 宏的回退，以及 Xen 的 `arm64/bpi.S` [读]，与两者逐条相同。

### 不做的部分与理由

- **对 guest 的 ARCH_WORKAROUND_1/2/3 回答不变**：本板上的 guest Linux 不查询它们。A76 有 CSV2，v2 不查 WA1；BHB 按 MIDR 自选循环，
  排在固件 WA3 之前；v4 有 SSBS。A55 三张安全表里都有 [读 `proton-pack.c`]。Xen 在循环方案下对 WA3 也回 NOT_SUPPORTED [读]。
  重开条件写在 ADR-0022。
- **vCPU 切换时不做事**：A 的历史在进入 EL2 时已被循环冲掉，B 不会带着 A 的历史运行；KVM 也不做 [读]。v2 方面，CSV2 按含 VMID 的
  硬件上下文隔离预测目标 [记]，每个 VM 的 VMID 不同。
- **其他核**：A55 不受影响；其他受影响的核（例如 k=32 的 A78）不在本板上，按 `shortcut:` 注释的条件再加。
- **不转发到固件**：板上 BL31 是厂商的 v2.3，早于 TF-A 修复 BHB 的版本 [网：TFV-9 写 v2.6 及之前受影响]；而且循环是本地方案。
- **EL2 的 SSB**：SCTLR_EL2 的 DSSBS 为 0，进入 EL2 时 PSTATE.SSBS 为 0，A76 的 SSB 在 EL2 已被禁止 [读 head.S、el2_mmu.c]。
- 不做 ClearBHB / ECBHB 探测、eret 之后的 `sb`、`-fno-jump-tables`。

### RED 与变异（`bhb/green/mutants/`）

- RED：develop 上 `test-qemu-regtrap`（cortex-a76）缺启动那一行，rc=2；`test-qemu-impdef`（cortex-a72）把这一行列为禁止，develop 上通过。
- 变异：

| 变异 | 结果 |
|---|---|
| 写错 part 号 | regtrap 场景杀死（缺启动行） |
| 循环后不恢复 x0 | regtrap、ctxsw、glog、pmu 四个 A76 场景杀死；serror 跑在 A72 上，不受影响 |
| 去掉一个槽的循环 | **存活**（regtrap、ctxsw、glog、pmu、serror 都通过）：QEMU 不模拟 BHB，没有场景看得出来 |

存活的那个只有代码审查和表尾 `.org` 的结构守着；没有加 objdump 检查，因为现有的静态检查都不反汇编镜像，没有地方放它。

### 门禁

fix `35c66e04` / test `07fe5dc7`（`gate/sum`），全部通过：

- QEMU（D）：`make test` ×2，各 59 行 `ALL PASS`，与 develop 相同；`make test-linux` ×2；30 分钟 soak（1801 s，30 个样本）；`dm_tee`。Linux 与 soak 的日志里没有 `unhandled sysreg`、Oops 或 lower-EL exception。
- 本机：host-test 98 行 PASS，静态检查通过；x86 与 develop 一致。反汇编：`hv_vectors_bhb` 有 8 个循环，`hv_vectors` 没有，两张表都按 2 KB 对齐。

评审：PASS。小意见（把启动行的宏移到 cpu.c、加一项反汇编检查）是可选的，没有采纳：8 个入口在同一个宏体里，漏掉一个只能是有意改动。

### RK3588

1 次上电（`board/sum`），中间用板上专用的 PSCI SYSTEM_RESET 回到 U-Boot：develop 计时 → fix 计时 → Linux 回归（`HV_SEA=1`）。

- 启动行只出现在 pCPU4–7，pCPU0–3 没有；develop 上都没有。
- Linux 回归通过：VM0、VM1、VM2 都应答，VM2 内存回收与 PMU 采样正常，外部 abort 检查通过，日志里没有 `unhandled sysreg`、Oops 或 lower-EL exception。VM2 最后一次启动在 pCPU7 / pCPU6（A76）上，两个 vCPU 都正常启动，走的就是新表。
- `vulnerabilities/*` 只在 VM0、VM1 和跑在 A55 上的 VM2 里读过：`spectre_v2`、`spec_store_bypass` 都是 `Not affected`，与 A55 相符。A76 上的 VM2 没有读这些文件；它的启动日志检测到 `Spectre-v4` 与 `Spectre-BHB`，与修改前的日志相同。

### 开销

HVC 往返（`HC_VERSION`，预热 100 次后取 2000 次），平均值：

| 核 | develop | fix | 差 |
|---|---|---|---|
| A55（pCPU0） | 0.222 µs | 0.221 µs | 无变化 |
| A76（pCPU4） | 0.841 µs | 0.922 µs | +0.080 µs |

板上计数器的步进是 0.292 µs，单次的最小、最大值分辨不出差别，只有平均值有意义。裸机场景不调频，测量时 A76 的主频不知道：A76 比 A55 慢，
说明它很可能停在低频，所以 0.080 µs 不能直接换算成上面估算的周期数。

### 已知缺口

1. 去掉一个槽循环的变异存活，见上。
2. 只列了 A76；其他受影响的核要按 Linux 的表取 k（`shortcut:` 注释）。
3. 板上 TF-A 对 WA1/2/3 怎么回答没有实测；不转发，所以不影响本片。
