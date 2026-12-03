# HV-048：销毁 / 复位 VM 时的直通中断绑定

**状态**：完成，评审结果见下文。
**Linear**：H-248（HV-Extended）。**来源**：HV-045/ARM 关卡② 评审 m1；AMD-Passthrough 的已知缺口“`HC_PTDEV_ASSIGN` 的绑定在销毁时不释放”（H-274）与此同源。
**架构覆盖**：通用层（`common/irq/ptdev.c`、`common/vm/vm_lifecycle.c`、`common/hypercall/hypercall.c`），ARM 与 AMD 共用；x86 删掉了自己的那份释放。
**排期决定**（2026-12-03，架构师）：Intel-Core 卡在 `/dev/kvm` 权限上（用户操作），期间从 HV-Extended 取这张票：它是两条已交付线（ARM、AMD）共有的缺陷，在 TCG 和 ARM QEMU 上都能验证，不扩大任何批次的范围。

## 选择

票面给了两个方案：VM 还有绑定时 reset / destroy 返回 `EBUSY`，或者自动释放。按操作分开选：

| 操作 | 做法 | 理由 |
|---|---|---|
| destroy | 自动释放全部绑定（`ptdev_release_vm`） | 与 ACRN `shutdown_vm` 相同；`EBUSY` 会让 DM 崩溃后的 VM 永远销毁不了 |
| reset | 保留绑定，逐个重新布置（`ptdev_reset_vm`：unbind → 拉低电平线 → 清 active → bind） | 设备仍属于这个 VM，ACRN `reset_vm` 也不动 ptirq；但旧 guest 不会再 EOI，被持有的源必须重新放开：x86 的引脚一直屏蔽，arm64 的 SPI 一直 Active（HW=1 的 LR 随复位丢了） |
| `HC_PTDEV_ASSIGN` / `RELEASE` | 持目标 VM 的生命周期锁；EMPTY 槽拒绝 ASSIGN | 与 create / reset / destroy 串行；EMPTY 槽没有配置可路由（x86 的 bind 读 `m->config`），也没有 destroy 来释放 |

reset 时 arch 不再接受某个源（`vm_arch_ptdev_bind` 返回 -1），就释放这个绑定，不留半配置状态。

锁序：生命周期锁 → `ptdev_lock` → arch（IOAPIC 锁 / GIC）。`virq_eoi` 在调用 `ptdev_eoi` 前已放开 virq 锁，`ptdev_lock` 内再取 virq 锁（claim、release、拉低电平）与 assign / release 已有的顺序相同。

```mermaid
sequenceDiagram
    participant S as Service VM（DM）
    participant H as hypercall.c
    participant L as vm_lifecycle.c
    participant P as ptdev.c
    participant A as arch（IOAPIC / GIC）
    S->>H: HC_PTDEV_ASSIGN(VM1, GSI, pin)
    H->>L: vm_lc_lock(VM1)
    H->>P: ptdev_assign
    P->>A: vm_arch_ptdev_bind
    S->>H: HC_VM_RESET(VM1)
    H->>L: vm_reset（持生命周期锁）
    L->>P: ptdev_reset_vm
    P->>A: unbind（静默、清 Active）
    P->>P: 拉低线、active = false
    P->>A: bind（重新放开）
    S->>H: HC_VM_DESTROY(VM1)
    H->>L: vm_destroy
    L->>P: ptdev_release_vm
    P->>A: unbind；线与所有权放回
```

**模式**：复用 ptdev 表和 `vm_arch_ptdev_*` 钩子，没有新接口给 arch。释放逻辑抽成 `drop()`，`ptdev_release`、`ptdev_release_vm` 和 reset 的失败路径共用。x86 原来在 `vm_arch_destroy` 里按配置表释放（`x86_vm_pt_release`），只覆盖配置表的绑定、漏掉 hypercall 做的绑定，现在删掉，由通用层统一处理；create 失败时 `x86_vm_pt_assign` 用 `pt_undo()` 撤销自己做过的 IOMMU 与中断绑定。

## 测试

- `ptdev_test` 新增一节（表满时先腾出两个槽）：
  - reset：VM1 的三个绑定各 unbind、bind 一次；线已拉低（再拉高是一次新的投递）；持有状态已清（迟到的 EOI 不放开物理源）；源再来仍投到 VM1；arch 拒绝重新 bind 的那个被释放（所有权与线都放回）；
  - destroy：VM1 的绑定全部静默并释放，VM0、VM2 的不受影响，释放的线和槽可以再用。
- `vm_lifecycle_test`：reset 调 `ptdev_reset_vm` 一次、不释放；destroy 调 `ptdev_release_vm` 一次；arch 拒绝 destroy 时都不调。
- `hypercall_test`：EMPTY 槽的 `PTDEV_ASSIGN` 返回 `EINVAL`，什么都不占。
- x86 `lifecycle.txt`（Service VM 驱动 VM1）：绑定 GSI 21 → 引脚 17（失败位 0x80）；reset 后再绑必须被拒绝，即绑定保留（0x100）；destroy 再 create 后再绑必须成功，即旧绑定已释放（0x200）。pc 机型上 GSI 21 没有设备驱动，只检查绑定本身。
- 变异检查：
  - host：去掉拉低电平、去掉清 active、去掉重新 bind、去掉 unbind、`ptdev_release_vm` 什么都不做，各自让 `ptdev_test` 失败；
  - QEMU：destroy 不释放得到 `x1=0x200`，reset 改成释放得到 `x1=0x100`，gate 都失败。

**没有验证到的**：
- arm64 没有专门的 QEMU 场景（静态 VM 不能 reset，ARM 的 DM 不做直通），它走的 unbind / bind 与 HV-019/ARM 已验证的释放 / 绑定是同一对钩子。reset 后物理源真的再次投递，只在 host-test 里用假 arch 验证。
- `lifecycle.txt` 的 0x100 只证明绑定在 reset 后还在（所有权仍被占用），不证明主机引脚重新路由并解除屏蔽；那一步由 host-test 的 unbind / bind 次数覆盖。

**已知缺口（评审 M1）**：arm64 上，设备在 reset 时仍拉着电平线，重新 bind 后 SPI 立刻到达，进了还没启动的 vCPU 的 `spi_pend`；这个 vCPU 第一次装载时 `vgic_init` 清掉 `spi_pend`，物理 SPI 就一直 Active。x86 没有这个问题（`vioapic_reset` 屏蔽 vRTE，guest 解除屏蔽时再放开主机引脚）。`HC_PTDEV_ASSIGN` 给 CREATED 状态的 arm64 VM 本来就有同样的窗口。现在走不到，所以记为 `ponytail:`，触发条件和改法写在 ADR-0037 的 HV-048 修订第 5 条。

## 独立评审（关卡②）

结论：approve with changes。评审核对了以下几点，都没有问题：
- 锁序：生命周期锁 → `ptdev_lock` → virq / IOAPIC / GIC，没有反向的路径；
- destroy 的顺序：两种 arch 的 unbind 都不用二级页表；
- x86 create 失败的撤销：不会重复释放；
- hypercall 的 EMPTY 拒绝：顺带消除了 x86 bind 对空 `m->config` 的解引用；
- 各测试都能抓到对应的变异。

| 发现 | 处理 |
|---|---|
| M1 arm64 reset：设备仍拉着电平线时，SPI 进了未启动 vCPU 的 `spi_pend`，首次装载被清掉，物理 SPI 一直 Active | 现在走不到（静态 VM 不能 reset，ARM 的 DM 不做直通），与已有的“ASSIGN 给 CREATED VM”是同一个窗口。按评审给的方案 (b)：`ptdev_reset_vm` 加 `ponytail:` 注释，ADR-0037 与本 spec 改正说法，写明触发条件和改法 |
| m1 hypercall 里锁内的嵌套三元表达式难读 | 改成 if / else |
| m2 spec 状态与评审节不一致 | 本节已填 |
| m3 `lifecycle.S` 的 0x100 只证明绑定还在，不证明重新放开 | 写进“没有验证到的” |
| n `sched_test` 链接了 `vm_lifecycle.c` 却没有 `ptdev.c`，靠 `--gc-sections` | 与已有的 `iommu_vm_release` 相同，不改 |

## 门禁

见 Linear H-248 的收口评论。
