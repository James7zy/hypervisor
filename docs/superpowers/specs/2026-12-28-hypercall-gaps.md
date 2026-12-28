# hypercall 已知缺口：逐条裁定与两处修复

日期：2026-12-28　状态：完成　基线：develop 5b4fd1c8（文中行号按基线）

## 问题

[hypercall 随机测试](2026-12-26-hypercall-fuzz.md) 留下 S1–S6，[HSM 映射记账](2026-12-26-hsm-map-bookkeeping.md) 留下 S4、S5，
另有两条：PCI INTx 的 assign 回 EINVAL，x86 无人认领的 MMIO 停住 vCPU。本片按现在的代码逐条裁定，只修代价小的真缺陷。

**结论：没有一条破坏隔离或泄漏。** 表中普通 Guest 能触发的有三条（日志、trace、停住自己），其余只有 Service VM 内核能触发。

## 裁定

“hc” = `hypervisor/common/hypercall/hypercall.c`。

| 缺口 | 谁能触发 | 后果 | 裁定 |
|---|---|---|---|
| F-S5 x86 `HC_GUEST_DONE` 每次都打印 | **普通 Guest**，ring 0，单 vCPU 即可无限重复 | 淹没 EL2 日志；打印期间占本 pCPU 与控制台。不破坏隔离 | **修**（G1） |
| F-S1 静态 VM 的 MEM_REGION 在平台设备窗口里凿洞 | Service VM 内核直接发 HVC。现有 hsm.ko 发不出：两个 UNMAP 都要求与自己的记录一致（`hsm_main.c:948`、`:1132`） | deassign 永远回 EBUSY，设备卡在该 VM，直到 destroy | **修**（G2），改 deassign，不加拒绝 |
| F-S2 GPA2HPA 不走 `vm_arg_target` | Service VM | 只读查询。查自己、查 EMPTY 槽都安全（表锁下查，没有根表就失败）。vmid 超过 16 位时回 EINVAL，而不是 ENODEV | 接受。错误码在 v1 冻结（ADR-0035） |
| F-S3 IRQLINE / PTDEV 可以指向调用者 | Service VM | 只给自己注入或绑定；VM0 不会被拆，`irq_shut` 不涉及 | 接受。`ptdev_settle` 在锁外是有意的（hc:643、:680） |
| F-S4 / H-S4 SET_MMIO_WINDOW 不查与陷入式窗口重叠 | Service VM 或 DM 的 bug。Guest 选不了窗口：DM 用固定的 PCI 窗口（`pci_core.c:515`） | MAP 可以盖住该 VM 自己的 vGIC / vITS / vUART，只伤这个 VM | 接受。DM 本来就能改写它的全部 RAM |
| F-S6 `trace_2l` 在角色检查之前（hc:803） | 普通 Guest | 每次陷入本来就记一条 `TRACE_VM_EXIT`（`vmexit.c:732`、`svm.c:634`、`vmx.c:998`），挪位置挡不住刷 trace，还会丢掉被拒调用的记录。仅调试构建 | 接受，保持现状 |
| H-S5 MAP 回滚失败时返回码与干净失败相同（hc:521） | 现在不可达：撤的是完整的段，不拆块 | HSM 会 unpin 仍被映射的页 | 不动。**改拆块或切段方式的那一片必须重查** |
| INTx（PCI 形式）回 EINVAL，应为 EBUSY | Service VM / DM，线刚从另一个仍在运行的 VM 释放时 | DM 打印 refused，只用 MSI 继续（`launch.c:72-83`）。DM 对 EBUSY 也不重试，只改码没有效果 | **未决**，由用户定：EINVAL 写在 `hypercall.h:165`，是 ABI |
| x86 无人认领的 MMIO 停住 vCPU | 普通 Guest | 只停它自己的 vCPU；vCPU0 要等 VM 复位（`start_ap`）。arm64 注入外部中止 | 不在本片。要先定语义（读全 1 或注入异常），还要改 SVM、VMX 与多份期望文件，见“未决” |

### 同类排查

- **vmid 超宽回 EINVAL**：MEM_REGION（hc:392）、IRQLINE（hc:568）、PTDEV（hc:617）与 GPA2HPA 相同。同一理由接受。
- **x86 的其他 Guest 可触发打印**：
  - INIT / SIPI（`vintr.c:215`、`:243`）：与 arm64 的 CPU_ON / CPU_OFF 同类，[日志限流](2026-12-24-arm-guest-log-throttle.md) 的 D4 已定不限流；`run_x86_linux_test.py:590` 精确匹配这两行。
  - vCPU parked 各行（`svm.c`、`vmx.c`、`vmexit.c` 的 `mmio_park`）：**有两个以上 vCPU 时没有上限**。vCPU0 反复向 vCPU1 发 INIT / SIPI，vCPU1 的第一条指令就让自己停住，每轮一行 SIPI、一行 parked。读代码得出，没有运行。本片不修，见“已知缺口”。
  - 复位 / 关机行：每次重启一行。
- **PCI 直通**：BAR 不能被凿洞（`pci_vdev_bar_hit`，hc:473），没有 F-S1 的问题。
- **静态配置的设备窗口**（`dev_win`）：Service VM 也能凿洞，但它从不 deassign，重建 VM 即恢复。接受（ADR-0038）。

## 事实

- G1：x86 `vmexit.c:200-203` 无条件 `printk`。arm64 同一行已经过 `vm_log_ok(…, VM_LOG_DONE)`（`arch/arm64/vmexit/vmexit.c:125`）；计数在通用的 `struct vm`，`vm_create` 清零。
- G2：`pt_mmio.c:96` 对整个窗口做一次 UNMAP。`s2_unmap` 要求整段都已映射（`s2_table.c`，`s2_prepare_range`），否则 EINVAL，于是回 `VM_DEV_EBUSY`，`owner[i]` 不清。
- 平台设备表：qemu_virt 只有 PL061，一页；rk3588 为空；x86 没有平台设备直通。
- deassign 与 MEM_REGION 都持目标的 `lc_lock`（hc:720、hc:400），deassign 期间映射不会变。
- **一次性实验**（host，`rk3588-gates/hcgaps/arch/`，不是产品代码）：
  - `s1-proto.log`，真实 `s2_table.c`：修复前凿洞后 deassign 回 -3，给 VM2 assign 也回 -3；原型修复后都是 0，而且洞里后来 MAP 的页仍在。
  - `done-proto.log`：2048 次 `HC_GUEST_DONE`，修复前 2048 行，修复后 10 行。
- 两处缺陷都没有在 QEMU 或板上复现。

```mermaid
sequenceDiagram
    participant S as Service VM 内核
    participant H as hypercall.c（持 VM1 的 lc_lock）
    participant P as pt_mmio.c
    participant T as VM1 的 Stage-2
    S->>H: DEV_ASSIGN(VM1, PL061)
    H->>P: vm_arch_dev_assign
    P->>T: MAP 窗口；owner = VM1
    S->>H: MEM_REGION(VM1, UNMAP, 窗口里的一页)
    H->>T: UNMAP 成功（静态 VM 没有窗口限制）
    S->>H: DEV_DEASSIGN(VM1, PL061)
    H->>P: vm_arch_dev_deassign
    alt 修复前
        P->>T: UNMAP 整个窗口
        T-->>P: EINVAL（有洞）
        P-->>S: EBUSY，owner 仍是 VM1；重试也一样
    else 修复后
        loop 窗口的每一页
            P->>T: 仍是 GPA = HPA 才 UNMAP
        end
        P-->>S: OK，owner 清空
    end
```

## 设计

- **G1**：x86 的 `printk` 前加 `if (vm_log_ok(v->owner, VM_LOG_DONE))`。Guest 看到的寄存器与 RIP 不变。
- **G2**：`vm_arch_dev_deassign` 逐页处理窗口：`vm_arch_gpa2hpa(m, p, &pa) == 0 && pa == p` 才 UNMAP 这一页；已经不在的页跳过；
  真正的 UNMAP 失败仍回 EBUSY 并保留 owner，重试从剩下的页继续。
- **G2 新带来的限制**：窗口若含 2 MB 块（2 MB 以上且对齐），撤第一页要拆块，需要一个空闲表页；整段 UNMAP 不需要。
  实测（`green/limit.log`，2 MB 窗口、表页用尽）：修复前 deassign 回 0，修复后回 EBUSY 且设备仍归原 VM；有空闲页后重试回 0。
  没有板子列这么大的设备（qemu_virt 一页，rk3588 为空）；代码里有 `shortcut:` 注释，列了这样的设备就改成按块撤。
- **锁**：不变，`lc_lock` → `pt_lock` → `s2_op_lock`；查地址与 UNMAP 各取一次 `s2_op_lock`，不嵌套。
- **模式**：没有新结构、新钩子。放弃的方案：
  - 像 PCI BAR 那样让 MEM_REGION 拒绝。要加一个 arch 钩子和各处假实现，还收窄了 ADR-0038 有意留给静态 VM 的自由；
  - 先整段 UNMAP，失败再逐页。洞里若已 MAP 了 Service VM 的页，整段会成功并把那一页一起撤掉。

**不做**：改任何错误码、调用号或结构；改 hsm.ko、DM、`hsm_test`；窗口重叠检查；x86 MMIO 语义；INIT / SIPI 与 parked 行的限流。

**兼容**：在现有板子上没有调用从成功变成拒绝。可见变化有两处：窗口有洞时 deassign 由 EBUSY 变为 OK；洞里换上的页不再被 deassign 撤掉。DM 不调用 DEASSIGN（只有包装函数），`hsm_test dev deassign` 只走无洞路径。门禁镜像不用换。

## 验收标准

| # | 标准 | 怎样会假通过 |
|---|---|---|
| A1 | `x86_vmexit_test`：同一 VM 连发 2048 次 `HC_GUEST_DONE`，恰好 10 行（前 8 次，以及第 1024、2048 次） | 假 `printk` 不计数；多次 `fresh()` 之间没清 `log_count` |
| A2 | 每次调用（打印与不打印的都查）RIP 前进 3，RAX 与 RDI 不变，不进 `hypercall_dispatch` | 只查第一次，漏掉把 `return` 也放进 `if` 的写法 |
| A3 | 另一个 VM 的第一次仍打印；CPL 3 仍回 EPERM、不打印、不计数 | 两个 VM 共用一个 `struct vm` |
| B1 | `pt_mmio_test` 链接**真实的** `s2_table.c` 与 `pgpool.c`：assign → 撤掉窗口里的页 → deassign 回 0 → 另一个 VM 能 assign | 用只返回固定值的假 Stage-2，不会因有洞而失败 |
| B2 | 洞里 MAP 了别的 PA：deassign 回 0，那一页仍映射到原 PA | 只看返回值 |
| B3 | 窗口至少 3 页的构建（测试里重定义 `BOARD_PT_MMIO_DEVS`）：洞在首、中、尾各一次，deassign 后窗口里没有 GPA = HPA 的页 | 板上只有一页，循环写错也看不出 |
| B4 | UNMAP 真正失败（注入）：回 EBUSY，owner 保留；故障去掉后重试回 0 | 查询也一起失败，被当成“已不在”而回 0。查询必须照常成功 |
| B5 | 无洞路径、非 owner（ENODEV）、第二次 deassign（ENODEV）、destroy 释放：原有断言全部保留 | 为了变绿而改掉原断言 |

## 门禁范围

| 门禁 | 覆盖什么 |
|---|---|
| `make host-test` | A、B 全部。含 `hypercall_test` 随机测试：只是回归，它不链接 `pt_mmio.c` 与 x86 `vmexit.c`，**不能当作本片的证据** |
| `make test`、`make test-linux` ×2（D） | arm64 回归。Linux 门禁的 18 步 `dev assign/deassign` 与两轮 PL061 直通走 G2 的无洞路径 |
| `make test-x86`、`test-x86-linux`、`test-x86-dm`，SVM 与 VMX 各一次（D） | `done VM… (x1=…)` 的期望行仍出现 |
| RK3588 一次 | 只是回归：板上没有平台设备，走不到 G2 |

有洞的 deassign 不在 EL2 上验证：hsm.ko 发不出这个序列，为它加场景不划算。

## 结果

提交：

- `1dbd92eb [arch][fix] x86: throttle the guest-done line`
- `c9f251db [arch][fix] pt_mmio: take back a device whose window has a hole`
- `1fd0ed90 [tests][test] hypercall: guest-done flood and a holed device window`

证据在 `rk3588-gates/hcgaps/`。日志里的旧提交号 5b91caf8、07cd8d2b、a354b3b8 依次对应上面三个，代码树相同，只重排了一条提交信息。

**RED**（测试放在基线上，`red/base-run1.log`）：

| 测试 | 基线 | 1fd0ed90 |
|---|---|---|
| `x86_vmexit_test` | FAIL：2048 次打印 2048 行，应为 10 行 | PASS，6254 条断言 |
| `pt_mmio_test`（一页窗口） | FAIL：有洞回 -3；填了洞的页被撤掉 | PASS，90 条 |
| `pt_mmio_claim_test`（静态占用） | PASS | PASS，16 条 |
| `pt_mmio_win3_test`（三页窗口，新） | FAIL | PASS，1462 条 |

- `pt_mmio` 三个测试现在都链接真实的 `s2_table.c` 与 `pgpool.c`。每页取“保留、撤掉、换成别的页”三种状态的所有组合。
- **逐提交**：三个提交各自通过 `make host-test`；qemu、rk3588、svm、vmx 四种构建无警告（`green/hosttest-*.log`、`green/builds.log`）。
- **变异**（`green/mutants.log`）：23 个，抓到 22 个。存活的 p9 去掉了循环的出错即停，但保留错误码：出错后多撤几页，仍回 EBUSY 并保留 owner，重试照常成功。无害。
- **实现方在 D 上的运行**（a354b3b8，与 1fd0ed90 同树，`green/gate.rc`）：`make test`、`make test-x86` 的 SVM 与 VMX 都是 rc 0。
- **独立评审**：通过。
- **最终门禁（D）**：在叠放后的 6a9490e1 上跑（本片三个提交在最底，上面是 vGIC 一片），日志在 `rk3588-gates/stack4/gate/`。
  - 通过：`make host-test`、`make test`、`make test-linux` ×2、`test-x86` 与 `test-x86-dm` 的 SVM 和 VMX、`test-x86-linux` VMX、OP-TEE、30 分钟 soak。
    两次 `test-linux` 都走完 18 步 assign / deassign 与两轮 PL061 直通。
  - **`test-x86-linux` SVM 第一次失败，重跑一次通过**（`xlin-svm.log`、`xlin-svm-r2.log`）：VM2 的 shell 少了一行 `GATE_167_END`，脚本等到超时。
    - 原因在 Guest 用户态：busybox ash 装 SIGCHLD 处理函数时没带 `SA_RESTART`，孤儿进程恰好在 ash 写这一行时退出，`write` 被打断，这一行就丢了。
    - 依据：失败那次 Guest 串口的发送计数是 5014，这一行若发出应为 5032。在本机上用 busybox 复现：345600 条命令丢 17 次，加上 `SA_RESTART` 后 0 次（`rk3588-gates/lostline/arch/`）。
      失败那次运行本身没有抓到信号。
    - 旧代码树 dfc570d8 在同一步有过同样的失败（`rk3588-gates/hsmfuzz/gate/xlin-svm.log`）。本片在 x86 上只改 `HC_GUEST_DONE` 的打印，Linux 不发这个调用。
- **RK3588**（同一个 6a9490e1，1 次上电，`rk3588-gates/stack4/board/`）：Linux 回归通过，包括 VM2 启动、复位与回收、VM1 重启、CPU 热插拔、DM 重复启停。只是回归，走不到本片的两处改动。

### 没有覆盖

- 有洞的 deassign 只有 host 测试，没有在 EL2 上跑过。
- x86 的重复调用也只有 host 测试；QEMU 场景只证明前几次仍打印。

## 已知缺口

1. **x86 的 parked 行可以刷日志**：两个以上 vCPU 的 Guest 用 INIT / SIPI 循环触发（见“同类排查”）。只淹没日志，不破坏隔离。
   要修就限流 parked 各行；INIT / SIPI 两行有门禁精确匹配，不动。
2. **多页设备 deassign 中途失败**：回 EBUSY 时前面的页已撤，owner 仍是该 VM。Service VM 若不重试而直接启动它，Guest 会缺这几页。
   现在没有板子列多页设备。
3. **窗口含 2 MB 块时 deassign 要一个空闲表页**：见“设计”。

## 与 Stage-2 拆块一片的交集

- 本片只改 `arch/arm64/guest/pt_mmio.c`，它经 `vm_arch_mem_region` / `vm_arch_gpa2hpa` 调用 Stage-2；不改 `s2_table.c`、`stage2.c`、`vm.c`。
- [那一片](2026-12-28-stage2-live-split.md) 裁定不改代码，两片没有代码冲突。
- H-S5 仍不可达：它确认 MAP 的回滚在各段 map 的边界上，不拆块。
- 本片给 CPU 的 Stage-2 添了一个可能拆块的调用方：G2 对 2 MB 以上窗口的逐页 UNMAP。目标是 CREATED，没有 vCPU 在跑；平台设备也不进 SMMU 域。

## 未决（由用户决定）

1. **PCI INTx 的 assign 是否改回 EBUSY**：要改已写明的错误码。建议连同 DM 重试一起做，否则不做。
2. **x86 无人认领的 MMIO 是否单独立片**：现在停住 vCPU。要先定语义：读全 1，或注入异常。
