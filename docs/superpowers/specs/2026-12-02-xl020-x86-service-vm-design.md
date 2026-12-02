# XL-020 x86 Service VM：VM0 的特权经 VMMCALL 端到端，VM2 槽位单独占 pCPU

> **归属**：[H-261](https://linear.app/jamestam/issue/H-261)，批次 AMD-DM 的第一张票。**状态**：设计已过 gate ①（approve with changes，已并入，见文末）。
> **前提**：ADR-0034（x86 hypercall 寄存器）、ADR-0038（post-launched VM2）、ADR-0042（x86 guest 平台描述）；已知缺口 [H-260](https://linear.app/jamestam/issue/H-260)（两个 Linux VM 共用 pCPU 时 host 崩溃）。

## 现状

x86 的 Linux profile（`HV_GUEST=linux`，`CONFIG_NR_VMS=3`）已经与 arm64 同构：

| VM | 角色 | pCPU | 状态 |
| -- | -- | -- | -- |
| VM0 | Service VM（`vm_is_service`：`id == 0`） | 0/1 | 静态 |
| VM1 | 静态 User VM | 2/3 | 静态 |
| VM2 | post-launched 槽位 | 2/3 | EMPTY，等 DM 创建 |

缺口有三个：

1. **VM2 与 VM1 共用 pCPU2/3。** DM 一旦创建 VM2，就落进 H-260 的崩溃条件（两个 Linux VM 在一个 pCPU 上交替运行）。
2. **没有证据表明 Service VM 的特权在 x86 上端到端生效。**
   - `do_vmmcall` 拒绝 CPL ≠ 0 的调用，所以只有 guest 内核能发起 hypercall。
   - `hypercall_dispatch` 按 `vm_is_service` 给角色。
   - 但还没有一个 Linux guest 真正从内核发过 VMMCALL。
3. **x86 guest 内核关了模块。** HSM（HSM-007/AMD）是内核模块，没有模块支持就装不上。

## 决定

### D1：VM2 放在 pCPU4/5，x86 板子改为 6 个 pCPU

- `board.mk` 的 `board-nr-cpus` 从 4 改为 6。
- `board.h` 新增 `BOARD_DM_VM_VCPU_PCPU {4, 5}`，写法与 `BOARD_LINUX2_VCPU_PCPU` 相同。`vm_configs.c` 的 VM2 用 `#ifdef` 读它；arm64 不定义，保持 {2, 3}。
- 所有 x86 运行都用 `-smp 6`：`make test-x86-linux`，以及 `make test-x86`（`run_x86_test.sh`）。`vm_run` 会给 pCPU 1 到 `NR_CPUS-1` 逐个上电，MADT 里没有的 pCPU 会打印 `power-on failed`，而 x86 的期望文件禁止这一行（gate ① B1 更正）。`boot.txt` 改为 6 个 CPU。svm 测试 profile 不用 pCPU4/5，它们空闲。
- 为什么不选票面的另一个方案“这个 profile 去掉静态 VM1”：VM1 是 D2 里 `HC_EPERM` 那一半的非 Service 见证。
- 注释用 `shortcut:`，写明 H-260 修好后改回 {2, 3}。

### D2：特权的证据是一个测试模块 `hcver.ko`

- 位置：`tests/x86/linux/hcver/hcver.c`，GPL-2.0-only，同 HSM（ADR-0031）。它在 `init` 里发两次 VMMCALL，按 ADR-0034：
  1. `HC_VERSION`（RAX = 0）：取版本字；
  2. `HC_VM_QUERY`（a1 = 2，查别的 VM）：这是 Service VM 才能做的。
- 结果打印成一行：`hcver: version rc=… ver=0x… query(vm2) rc=… state=0x…`。
- `make test-x86-linux` 在两个 VM 里各 `insmod` 一次：
  - VM0：`rc=0`，`state=0x2`（`hc_vm_query` 的格式：id 2、不是 Service、0 个 vCPU 在线、EMPTY）；
  - VM1：`rc=-2`（`HC_EPERM`）；
  - VM1 的版本字与 VM0 的相同（比较，不写死，minor 升级不会让它失败）。
- 许可：`hcver.ko` 链接内核，按 ADR-0031 第 2 条的同一理由用 GPL-2.0-only。ADR-0031 只点名 `guest/hsm/`；是否把“树外内核模块”写成通用规则，由用户决定（ADR-0031 的决策人是用户）。
- `hcver.c` 带 `shortcut:` 注记：x86 HSM 能在 gate 里自己报 `HC_VERSION` 后删掉它。
- 它是测试工具，不是 HSM 的一部分。HSM-007/AMD 会把同样的 VMMCALL 封装进 `hsm.c`。

```mermaid
sequenceDiagram
    participant M0 as VM0 内核（hcver.ko）
    participant M1 as VM1 内核（hcver.ko）
    participant S as svm.c do_vmmcall
    participant D as hypercall_dispatch
    M0->>S: VMMCALL RAX=HC_VM_QUERY RDI=2（CPL 0）
    S->>D: caller=VM0
    D-->>S: hc_vm_query：target ≠ caller，但 VM0 是 Service：rc 0，RDI = 0x2
    S-->>M0: RAX=0
    M1->>S: VMMCALL RAX=HC_VM_QUERY RDI=2
    S->>D: caller=VM1
    D-->>S: target ≠ caller 且非 Service：HC_EPERM
    S-->>M1: RAX=-2
```

### D3：一个内核给所有 x86 VM，打开模块

- `x86-linux.config`：`CONFIG_MODULES=y`，其余取 defconfig 默认（`MODULE_UNLOAD` 开，HSM 开发需要 `rmmod`；签名和 MODVERSIONS 关）。
- `build.sh` 对着同一棵 `linux-build` 构建 `hcver.ko`，放进 initramfs 的 `/lib/hcver.ko`。
- 两个镜像重新钉 sha256。
- HSM 需要的其他内核配置（tun、块设备、ext2）随用到它们的票加，这里不提前加。

### 不在本票

- Service VM 的 RAM 大小：ADR-0038 让 DM 从 Service VM 的 RAM 里给 VM2，到 DM-004/AMD 再定。
- `BOARD_HSM_UPCALL_IRQ` 和 HSM 的 ACPI 设备：留给 HSM-007/AMD。
- 票面“做”里的 initramfs 带 `hsm.ko` 和 DM：现在两者都还不存在，分别转给 HSM-007/AMD 和 DM 的 AMD 票。tun、块设备、ext2 的内核配置也随用到它们的票加。

## GoF 检查

不引入新结构。

- VM2 的放置沿用 `BOARD_LINUX2_VCPU_PCPU` 那种板级覆盖：配置表里的 `#ifdef`，相当于一个最简单的策略注入点。
- `hcver.ko` 是测试替身，不进产品代码。
- 放弃的方案：为 pCPU 放置单独做一层“放置策略”。现在只有两个覆盖值，不值得多一层间接。

## 验证

- `make test-x86-linux` 连跑 3 次绿，含新的 `hcver` 检查；镜像重新钉住。
- `make test-x86`（`-smp 6`）、`make test`、`make test-linux`、`host-test`、`check-arch-boundary`、`test-x86-stub` 全绿。
- `vm_list` 显示 VM2 在 4-5、halted。

## 时间盒

半天。到期没做完的部分记为已知缺口，转入 HSM-007/AMD。

## gate ① 评审（独立子代理，2026-12-02）

结论：**approve with changes**。1 个阻断、5 个次要、2 个 nit，都已处理：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 阻断 | `NR_CPUS = 6`、`-smp 4` 时，`vm_run` 对 pCPU4/5 打印 `power-on failed`，`make test-x86` 失败 | `run_x86_test.sh` 改 `-smp 6`，`boot.txt` 改 6 个 CPU；不放宽期望文件，也不让缺席的 pCPU 返回成功（它的 APIC ID 是 0，会把 kick 发给 BSP） |
| 2 | 次要 | gate 没检查“VM2 EMPTY”和“版本字相同” | VM0 断言 `state=0x2`；VM1 的版本字与 VM0 比较 |
| 3 | 次要 | ADR-0031 只给 `guest/hsm/` GPL 例外 | 按同一理由用 GPL-2.0-only，写在本 spec；是否改 ADR 交给用户 |
| 4 | 次要 | 票面范围收窄没写全 | “不在本票”写明 `hsm.ko` / DM / 内核配置的去向，以及不选“去掉 VM1”的理由 |
| 5 | 次要 | `architecture-x86.md` 的 pCPU 布局要更新 | 已更新 |
| 6 | 次要 | 共享目录里的镜像已被覆盖，develop 上的 gate 会 sha 不符 | 旧镜像备份在 `x86-linux-gate/pinned-hv054/`；本分支合入时一起重新钉住 |
| 7 | nit | 时序图把 VM0 的通过写成“角色 SERVICE” | 改为 `hc_vm_query` 的 target 检查 |
| 8 | nit | “两个 Linux gate”、`MODULE_UNLOAD` 没说理由、`hcver` 何时删 | 改文字；`MODULE_UNLOAD` 回到默认开；`hcver.c` 加 `shortcut:` |

## gate ② 评审（独立子代理，2026-12-02）

结论：**approve with changes**。0 个阻断、1 个主要（提交拆分）、5 个次要、4 个 nit：

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 主要 | 拆分后的第一个提交把 VM2 移到 4-5，但 gate 的 `topology()` 还等 `2-3`，单独跑不过 | gate 的 `-smp 6` 和 `4-5` 正则随第一个提交；`hcver` 检查随测试提交 |
| 2 | 次要 | 提交标题的组件名不能有空格 | 用 `x86:` |
| 3 | 次要 | 查询被拒时模块打印的 `state` 是写死的 0，断言等于没查 | 打印原始 RDI；VM1 断言 `0x0`，证明被拒的查询不泄漏 VM2 的信息 |
| 4 | 次要 | `Kbuild` 没有 SPDX 头（ADR-0031 §4） | 加上 GPL-2.0-only |
| 5 | 次要 | `tests/` 下的 GPL 文件要由用户确认 | 在 Linear 同步和报告里明确交给用户 |
| 6 | 次要 | `current-architecture.md` 还写“起 4 个 pCPU” | 改为 6 个，并更新 x86 现状 |
| 7 | nit | `vm_configs.c` 的 VM2 注释还写 pCPU2/3 | 加“板子可以放到别处（x86：board.h）” |
| 8 | nit | `board.mk` 没写何时改回 4 | 写明与 board.h 的 shortcut 一起改回 |
| 9 | nit | ADR-0038 §2 只写了 {2,3} | 加一条 XL-020 修订 |
| 10 | nit | `x86-linux.config` 里两行只是重复默认值 | 保留，作说明 |
