# ARM：Service VM 可以同时拉起两个 VM

- 状态：**已实现，关卡②通过**。关卡①通过（设计审查 PASS，条件 C1–C5 已并入）。提交（叠在 [dm-rng-seed-wait](2026-12-30-dm-rng-seed-wait.md) 上）：`b720a2a6`（占用规则）、`78e439df`（MAC）、`90b1e455`（槽位与池）、`89f3470c`（测试）。日期 2026-12-30。跟踪：Jira HV-8（无单独事项）
- 基线：develop `185c06fb` 加 [dm-rng-seed-wait](2026-12-30-dm-rng-seed-wait.md)（设计时为 `10b07f23`）
- 风险：R2（多一个 VM 槽位；改了三个架构共用的 pCPU 占用规则）
- 证据：`hv-artifacts/rk3588-gates/dmvm3/arch/`（原型 `cand.diff`；结果 `exp.txt`、`exp-c1.txt`、`builds.txt`、`host-test-proto.log`）

证据等级：**H** = 在 host 上跑过；**R** = 读源码；**I** = 推断。**Q** = QEMU 数据，注明来自哪一片。本片实现后的结果在第 11 节；第 1–5 节的 H 是设计时的原型。

## 1. 缺口

ACRN 模型里，Service VM 为每个 User VM 各起一个 DM 进程。本工程的 Linux 配置只有 3 个槽位：Service VM、静态 VM1、一个由 DM 拉起的 VM2。**第二个由 DM 拉起的 VM 没有地方放。**

- `Makefile` 的三个 Linux profile 都是 `CONFIG_NR_VMS=3`；`vm_configs.c` 只有 `[2]` 是 `VM_LOAD_POST_LAUNCHED`（R）。
- 用户看到的（R，没有在 QEMU 上跑）：
  - `hyper-dm --vmid 3 --kernel …`：`vm_by_id` 找不到，`HC_VM_CREATE` 回 `ENODEV`；
  - VM2 在运行时再用 `--vmid 2`：槽位不是 EMPTY，回 `EINVAL`。
- 每次都会碰到，与时序无关。新断言“至少两个 post-launched 槽位”在今天的配置上失败（H，`exp.txt` 的 RED-3vms）。

其余部分早已按多个 VM 写好：

| 部分 | 现状 |
|---|---|
| HSM | 消费者、电源事件、memseg、ioeventfd/irqfd 都是 8 个 vmid（R） |
| io_req 页 | 上限 8（R） |
| 生命周期、亲和、vGIC、Stage-2 | host 模型测试已用 VM2、VM3 两个 DM VM（`lifecycle_model_test`、`hcall_race_test`、`vm_lifecycle_test`、`stage2_race_test`） |

```mermaid
flowchart LR
    subgraph VM0["Service VM"]
        D2["hyper-dm --vmid 2"]
        D3["hyper-dm --vmid 3（本片）"]
        H["hsm.ko：按 vmid 的消费者"]
        D2 --> H
        D3 --> H
    end
    H --> HV["hypervisor"]
    HV --> VM2["VM2：槽位 2，VMID 3"]
    HV --> VM3["VM3：槽位 3，VMID 4（本片）"]
```

## 2. 范围

做：

1. arm64 的 Linux profile 增加槽位 3，post-launched。
2. pCPU 占用规则改为“先占者得”（3.2 节）：有了 VM3，旧规则会让正在重启的实时 VM2 被销毁。
3. SMMU 表池按两个 DM VM 估算，并加编译期断言。
4. virtio-net 的 MAC 随 vmid 变，否则两个 VM 接到同一个网桥时地址相同。单独一个提交，合入时换镜像。

**范围裁定**：在 ACRN 模型的目标之内（每个 User VM 一个 DM），不改公开 ABI，不需要用户批准。

不做：

- x86：保持 3 个槽位。占用规则在共用代码里，所以 x86 镜像会变，要跑 x86 门禁（第 7 节）。
- 运行期由 DM 提供 VM 配置（`hypercall.c` 的 `ponytail:`）：要改公开 ABI，须用户批准。
- 第三个及更多由 DM 拉起的 VM；每个 VM 多于 4 个 vCPU；VM RAM 大于 128 MB；一个 VM 多块盘或多张网卡。
- `stage2.c`、`s2_table.c`、ITS 命令路径、`vgic_sgi.c`：不需要改。需要改就停（第 8 节）。

## 3. 设计

### 3.1 槽位

- `Makefile`：`LINUX_NR_VMS_arm64` 为 4，`LINUX_NR_VMS_x86` 为 3，三个 Linux profile 按 `ARCH` 取。分成两个变量，是因为 host 测试在 `ARCH=x86` 时也编译 arm64 的配置表，要一直用 4。
- `vm_configs.c`：`[2]` 与 `[3]` 只差 VMID（3 和 4），由局部宏 `DM_VM_SLOT(vmid)` 写一次。
- VM3 的默认 pCPU 与 VM2 相同，{2,3}：两者按 10 ms 时间片共享。要分开就用 `--cpu_affinity`，8 核的 RK3588 上例如 `4,5`。
- guest 布局、设备树、RAM 窗口与 VM2 相同；DM 不需要知道自己是第几个。

### 3.2 谁占着 pCPU（C1）

**问题**（评审用 `vm_lifecycle_test` 的框架在 host 上复现）。`affinity_check` 把所有不是 EMPTY 的 VM 都算作占用者，包括刚创建、还停在板级默认 {2,3} 上的：

1. 实时 VM2 占着 {2,3}，guest 重启，`vm_reset` 后是 CREATED，DM 在重新装镜像；
2. VM3 的 DM 执行 `VM_CREATE`，VM3 也停在 {2,3}；
3. VM2 的 `VM_START` 重新检查，得到 EBUSY，`launch.c` 走 `launch_stop`：**VM2 被销毁**。

实时 VM2 第一次启动时，从创建到启动之间也有同样的窗口。

**规则**：由 DM 拉起的 VM，从 `SET_AFFINITY` 或 `VM_START` 成功起占有它的 pCPU，复位期间不放，直到销毁。只创建、还没有占有的 VM 不挡别人。静态 VM 照旧始终算数。先占者得。

```mermaid
sequenceDiagram
    participant D2 as VM2 的 DM
    participant HV as hypervisor
    participant D3 as VM3 的 DM
    Note over HV: 实时 VM2 占有 2,3
    D2->>HV: VM_RESET（CREATED，仍占有）
    D3->>HV: VM_CREATE
    HV-->>D3: OK，默认 2,3，未占有
    D2->>HV: VM_START
    HV-->>D2: OK（旧规则：EBUSY，VM2 被销毁）
    alt 不给 --cpu_affinity
        D3->>HV: VM_START
        HV-->>D3: EBUSY，只销毁 VM3
    else --cpu_affinity 4,5
        D3->>HV: SET_AFFINITY 4,5
        HV-->>D3: OK，占有 4,5
    end
```

实现，都在 `vm_lifecycle.c`：每个 VM 两个数，`creations[]`（第几次创建）和 `pcpus_held[]`（占有是哪一次创建取得的）。两者相等、且 `lc` 不是 EMPTY，才算占有。

- **取得**：`vm_set_affinity` 和 `vm_start` 成功时把当前的创建号记进 `pcpus_held[]`，与 `affinity_check` 在 `affinity_lock` 的同一个临界区里。两个 VM 不会都通过检查再同时占到同一个 pCPU。
- **结束**：不用清除。销毁把 `lc` 写成 EMPTY 的那一刻，占有就结束；下一次创建的号更大，旧的占有不再相等。
- **`creations[]` 在 VM 自己的生命周期锁下加一**，在它确认是 EMPTY 之后、以 release 写 CREATED 之前。`affinity_check` 先读 `lc`（acquire），再读创建号，所以看到新的 CREATED 就一定看到新的号，不会把旧占有算到新 VM 头上。
- 被拒的 create（VM 不是 EMPTY）不加一，活着的 VM 不会因此丢掉占有。
- `vm_reset` 不碰它。两个数组不放进 `struct vm`，汇编用的结构偏移不变。

**与关卡①的文本不同**：原文是一个标志，由销毁清除、不拿锁。试过的几种做法：

| 放弃的做法 | 原因 |
|---|---|
| 销毁清标志，不拿 `affinity_lock` | 总架构师要求取得与结束都不留竞争窗口 |
| 整个销毁期间持 `affinity_lock` | 销毁可能做 FLR，每个功能 0.1 到约 1.8 s，关着中断；别的 VM 的 START、SET 都要等 |
| 在销毁内部（已持 `lc_lock`）再拿它 | 锁序是 `affinity_lock` 在前，反过来会死锁 |
| 下一次 create 在 `affinity_lock` 下清标志（第一版实现，审查发现） | create 要等同一个 VM 慢销毁的 `lc_lock`，这期间占着 `affinity_lock`，又让别的 VM 等。HSM 不把 CREATE 与 DESTROY 串行，所以真会发生 |

**ABI 不变**：

| 调用 | 今天可能的返回 | 改后 |
|---|---|---|
| `VM_CREATE` | OK、EINVAL、EBUSY（上一个 guest 的 RAM 还没清完）、ENOMEM | 不变，也不检查亲和 |
| `VM_SET_AFFINITY`、`VM_START` | 已经包含 EBUSY | 码不变；以前因“只创建的 VM”而被拒的，现在成功 |

`hypercall.h`、`vm.h` 的注释把“亲和到”改为“占有”，并写明占有从何时到何时。

现有断言要改一处：`vm_lifecycle_test` 里“VM3 先创建就会挡住 VM2 的 start”写的正是这个缺陷，改为 VM2 能启动。

**查过的其它使用处**（R，都不用改）：`sched.c` 的暂停、重启与 dump 循环，`vm.c` 的 `vcpu_for_pcpu`、`vm_has_pcpu`、`vm_rt_pcpu_shared`（只管静态 VM），`irq_handler.c` 的 PMU / CNTP 唤醒循环，`ptdev`、`iommu`、io_req 页、ITS、OP-TEE 的按 VM 数组，以及 x86 的 svm、vmx、中断路径。x86 只有一个由 DM 拉起的 VM，检查又跳过自己，所以它的返回没有变化。

| 放弃的规则 | 原因 |
|---|---|
| 检查时忽略所有 CREATED 的 VM | VM3 会在 VM2 复位期间占走 {2,3} |
| 创建时就检查并拒绝 | VM3 必须先创建，才能说要 4,5 |
| VM2 的 DM 遇到 EBUSY 重试 | VM3 可以一直停在 CREATED，没有上界 |

### 3.3 资源

| 资源 | 今天 | 本片后 |
|---|---|---|
| 镜像末尾，上限 `0x40200000` | qemu_virt smmu `0x400f8000`，rk3588 smmu `0x4010b000` | `0x40105000`、`0x40118000`，各多 52 KB，仍剩 900 KB 以上（H） |
| Stage-2 表页，smmu profile 共 192 | VM2 用 2 MB 页时全部最多 14 页；用 4 KB 页时 VM2 一个占 68 页（Q，2026-12-12 的反证） | 两个 VM 都用 4 KB 页约 146 页（I），不改 |
| SMMU 表页 | 88，按一个 DM VM 的 64 张叶表估算 | **160**：两个 DM VM 都有直通设备、RAM 都是零散 4 KB 页时约 154（I）；仍在自己的 2 MB 块里，编译期断言通过（H） |
| 调度队列 | 3 × 4 = 12，上限 16 | 16，**正好用满**：以后加 VM 或 vCPU 要先加大 `SCHED_Q_MAX`，已有断言会在编译时拦住 |
| Service VM 内存 | VM2 用 128 MB，共 768 MB | 两个 VM 共 256 MB |

`pg_pool_init` 拒绝大于 `PG_POOL_PAGES`（smmu profile 为 192）的池，SMMU 会整个不启用，只留一行日志。`smmuv3.c` 加断言 `CONFIG_IOMMU_POOL_PAGES <= PG_POOL_PAGES`；池设为 200 时编译失败（H）。`Makefile` 的注释改为按 VM2 和 VM3 估算，并写明这个上限。

### 3.4 实时的代价（C4）

Service VM 启动时只留 64 个 2 MB 大页，正好一个 128 MB 的 VM。**VM2 已经用掉它们时，VM3 总是退回 4 KB 页**：

- 最多 32768 次 `MEM_REGION`（物理连续的页会合并，实际更少）。每次在 `s2_op_lock` 里写表项，再做两遍内部共享域广播的 TLBI 和 `dsb ish`。VM3 有直通设备时，SMMU 还要各失效一次。
- 对运行中的实时 VM2（R）：
  - TLBI 按 VMID 限定，VM2 的翻译不会被丢；
  - VM2 的核要应答广播，会不会因此停顿、停多久，**没有数据**；
  - VM2 有直通的 LPI 时，EL2 注入它也要拿 `s2_op_lock`，最多等当前持锁者做完一次操作。
- 已有的唯一数据（Q）：`--launch-test` 两轮 128 MB，4 KB 页 1.9–2.4 s，大页 0.8 s，即每个 VM 多约 0.55–0.8 s。这是 QEMU 的耗时，不能推出真机上的延迟。

本片在 RK3588 上**测量并记录，不设门限**：实时 VM2 在 A55 和 A76 上各测一次，1 ms 定时器，记中断处理函数晚了多少（中位、p99、最大），每种情形 10000 个样本：

| 情形 | 目的 |
|---|---|
| 没有 VM3 | 基线 |
| 反复创建、销毁 VM3，4 KB 页 | 代价 |
| 同上，VM3 用大页 | 代价是否来自页粒度 |

避开的办法不需要改代码：起 VM3 之前在 Service VM 里 `echo 128 > /proc/sys/vm/nr_hugepages`，并从 DM 日志的 `RAM in 2 MB pages` 确认。开机默认值不改：256 MB 大页会占掉 Service VM 三分之一的内存，而多数场景没有 VM3。测出来的代价若不可接受，再另立一片改默认值或合并 TLBI。

### 3.5 MAC

`virtio_net_init` 里末字节取 vmid。VM2 仍是 `52:54:00:12:34:02`，x86 的 VM2 也不变；VM3 是 `…:03`。`hyper-dm --vmid 1 --vnet` 给 VM1 的地址从 `…:02` 变成 `…:01`，以前与 VM2 相同。

### 3.6 模式与放弃的方案

不引入 GoF 模式：槽位表已经是表驱动，只加一行数据。占有标志是生命周期状态之外的一位；做成新的生命周期状态会让 `VM_QUERY` 的返回值变化，动到 ABI。

| 方案 | 为什么不选 |
|---|---|
| 运行期动态槽位 | 改 ABI；静态槽位已满足需求 |
| 直接加到 8 个槽位 | 队列、镜像、表页都要重估，没有需求 |
| 给 VM3 单独的默认 pCPU | qemu_virt 只有 4 个 pCPU；已有 `--cpu_affinity` |
| `--mac` 选项 | 没有人要；vmid 已经唯一 |

## 4. 验收

同一窗口内观察，避免“只有一个 VM 在跑”被误判为成功。

| 号 | 场景（QEMU，`make test-linux`） | 通过条件 |
|---|---|---|
| A1 | VM2 带现有设备运行，再起 VM3：`--vcon --vblk`（自己的盘副本）`--vnet tap1 --vrnd` | 两个都到 shell，`/proc/cmdline` 分别是 `hv.vm=2`、`hv.vm=3` |
| A2 | 两个 VM 同时读盘、读 hwrng、ping Service VM，各在自己的子网 | 两边都完成；`sched` 里没有一直停在 `BLOCKED_IO` 的 vCPU |
| A3 | 两个 VM 各写自己的盘并读回 | 内容各是自己的 |
| A4 | VM3 `reboot -f` | VM3 重新到 shell；VM2 的计数循环一直在走，没有收到复位 |
| A5 | 停掉 VM3 的 DM | VM3 销毁，`vm_list` 为 halted，表页回到起 VM3 之前的数；VM2 照常应答 |
| A6 | 实时 VM2 占着 3,2 时起 VM3，要 3,2 | 被拒（EBUSY），DM 退出码非 0，槽位 3 回到 EMPTY，VM2 不受影响 |
| A7 | VM3 里看 MAC | `52:54:00:12:34:03`；需要换过 DM 的 initramfs |
| A8 | VM3 运行时 `kill -9` VM2 的 DM | VM2 照常运行，VM3 照常应答；`--vmid 2 --reclaim` 收回后 VM2 能再起，VM3 不受影响 |
| A9 | 同时停掉两个 DM（两个 `kill -TERM` 连发） | 两个 DM 都 rc=0，两个槽位都 EMPTY；表页和 `HugePages_Free` 回到起它们之前的数 |
| A10 | VM2、VM3 都在时 VM1 重启 | VM1 重新到 shell；VM2、VM3 的计数循环没有停，没有收到复位 |
| A11 | 实时 VM2 占着 3,2 时起 VM3，**不给** `--cpu_affinity` | `VM_START` 被拒（EBUSY），DM 退出码非 0，槽位 3 回到 EMPTY，VM2 不受影响 |
| A12 | C1：实时 VM2 运行；`hsm_test` 创建 VM3 并停在 CREATED；VM2 里 `reboot -f` | VM2 重新到 shell，仍是实时。没有时序：旧规则下 VM2 必被销毁 |
| A13 | C2：`nr_hugepages=0`，VM1 持有 igb PF 并打开两个 VF；VM2 `--cpu_affinity 3 --rtvm --pt 0x280`，VM3 `--cpu_affinity 2 --rtvm --pt 0x282` | 两个 VM 的 igbvf 都起来，各自的 MSI-X 计数增加；两个 VM 新增的 Stage-2 表页 **> 88**；之后 `nr_hugepages` 恢复为 64 |

A13 的“> 88”是前提检查：SMMU 域照着同样的连续段建表，Stage-2 用量超过 88，才说明 88 的池不够、这一步能分辨 88 与 160。`pools` 命令不显示 SMMU 池，本片不加。A13 放在会用大页的步骤之后，免得内存碎片让 64 个大页恢复不了。

门禁内核没有 `CONFIG_BRIDGE`，所以 A2 用两个 tap、两个子网；同一网桥的情形只由 A7 和 host 测试间接证明。

## 5. 测试与变异

先提交 RED，一个 test 提交。

- **T1** `stage2_build_test`：至少两个 post-launched 槽位；所有 VMID 互不相同；原来只查 `[2]` 的全部断言改为逐个槽位执行，其中“不能当 peer”的 `peer_ram_vm` 取该槽位自己的下标，不再写死 2（C5）。编译用 `LINUX_NR_VMS`。
- **T2** `virtio_net_test`：vmid 3 的 MAC 末字节是 3。`dm_fuzz_test` 传入真实的 `ctx`，不再是 NULL。
- **T3** `vm_lifecycle_test`（C1）：实时 VM2 首次启动、复位两个窗口里 VM3 只创建，VM2 都能启动；VM2 复位期间 VM3 的 start 和 set 都被拒；VM3 按默认启动后，它的占有跨过自己的复位，到销毁为止。
- **T4** `run_linux_two_dm_test.py`：A1–A13；`topology()` 加上第 3 行。

原型结果（H，`exp.txt`、`exp-c1.txt`）：

| 情形 | 结果 |
|---|---|
| base 的 3 个槽位 | T1 失败 |
| base 的固定 MAC | T2 失败 |
| 变异：VM3 与 VM2 同一个 VMID（TLB 会串） | T1 杀 |
| 变异：VM3 写成静态 | T1 杀 |
| 变异：VM3 的 RAM 窗口是两倍 | T1 杀 |
| base 的占用规则 | T3 失败 |
| 变异：set 不占有；start 不占有；销毁不释放；复位时释放；忽略所有 CREATED | T3 全杀，五个 |
| 变异：SMMU 池 200 | 编译失败 |
| 原型 | T1、T2、T3、`virtio_vhost_test`、`dm_fuzz_test` 通过；整套 `make host-test` rc = 0；三项静态检查通过；qemu_virt、rk3588 各三个 Linux profile 和 x86 的 linux 都能编译 |

GREEN 还要在 D 上做两个变异：

- **SMMU 池改回 88**：A13 必须失败（VM3 的直通被拒）。若 A13 的“> 88”达不到，或 88 仍然通过，就**撤掉 88 → 160**，把“两个 VM 都直通且都用 4 KB 页时池可能不够”记为限制；断言和注释保留。
- **占用规则改回旧的**：A12 必须失败。

现有测试受影响的地方（R）：`hsm_fuzz` 会随机点名 vmid 3，以前回 `ENODEV`，现在真的会创建 VM3；它的 `clean` 已经处理 2 和 3。这增加了覆盖，也可能暴露新缺陷，见第 8 节。

## 6. 预算与时间盒

- 产品：≤ 60 行。提交：占用规则；MAC；槽位、SMMU 池与断言。占用规则排在槽位之前，历史上没有带缺陷的一步；MAC 也排在前面，这样写进 `linux-gate.sha256` 的镜像能从带着它的那个提交重建。实际新增 60 行、删 37 行。原型新增 47 行、删 28 行，含 `Makefile`。
- 测试：≤ 220 行，一个提交。原型的 host 部分新增 59 行。**实际约 420 行，总架构师接受**：其中 225 行是 A1–A13 的门禁脚本，在一个窗口里看两个 VM，不能拆小；查过重复，没有能删而不减弱检查的。
- 文档：一个提交，含第 10 节的 ADR 修订和 `current-architecture.md`（槽位；`affinity_check` 的占有规则）。Jira 编号由总架构师补。
- 时间盒：**一天半**，含上板。到期未完成的记为缺口。

## 7. 门禁

1. 每个提交：`make host-test`、`check-arch-boundary`、`check-offsets-target`、`check-atomics`；qemu_virt 与 rk3588 的三个 Linux profile，0 警告；x86 的 linux profile 能编译。
2. D：`make test`；`make test-linux` 三次；`make test-hsm-fuzz`；`make test-soak` 一次；OP-TEE `dm_tee` 一次（它的表按 VM 数分配）。
3. x86：占用规则和 DM 源码都是共用的，`test-x86-dm` svm、vmx 各一次，必须跑。x86 的 VM2 是 vmid 2，MAC 不变，它的 initramfs 本片也一起重建并换钉。
4. RK3588：两台静态 Linux VM 到 shell，再同时拉起 VM2（2,3）和 VM3（4,5），做 A1、A2、A4、A5、A12，以及 3.4 节的测量。

## 8. 停止条件

- 需要改 `stage2.c`、`s2_table.c`、ITS 命令路径或公开 ABI：停，交架构师。
- `hsm_fuzz` 因 VM3 暴露出缺陷：属于本片引入的就修；基线已有的记为后续缺口，不追加进本片。若它挡住门禁，停下裁定。
- 两个 VM 共享 pCPU 时 A2 完不成：先定位原因，不放宽时限。

## 9. 风险与已知缺口

- G1 先占者得，不看谁更重要：DM 没给 `--cpu_affinity` 的 VM2，到 START 才占有；在那之前实时 VM3 可以先占走，VM2 的启动就被拒。要保证，就显式给出亲和。
- G2 实时 VM 占住 {2,3} 后，qemu_virt 上没有别的 pCPU 给 VM3，只能被拒。这是独占规则的本意。
- G3 两个 VM 同时满载、直通设备又都用零散 4 KB 页的表页用量只是推断。
- G4 上限仍是编译期的 2 个 DM VM。触发条件：需要第三个时，先裁定运行期配置（ABI）。
- G5 测试多拉起一次 VM，`make test-linux` 会变长，没有测。
- G6 两个 DM 用同一个 `--vblk` 文件：没有加锁，两个 guest 会写坏同一个文件系统。今天 VM1 和 VM2 的 DM 之间也一样。操作者要给每个 VM 自己的盘。
- G8 某个 VM 正在慢销毁时，对**同一个 VM** 调 START 或 SET_AFFINITY，会占着 `affinity_lock` 等它的 `lc_lock`，别的 VM 的 START、SET 就跟着关中断等 0.1 到约 1.8 s。develop 早就这样，本片不改；CREATE 不再有这个问题。
- G9 创建号与 `lc` 的读写次序没有测试守住：两个次序变异在原样下都活着，加宽窗口后才被杀（第 11 节）。改 `create_locked` 或 `affinity_check` 时要重看这两处。
- G7（已测，2026-12-30）VM3 反复创建对实时 VM2 的影响见第 11 节：定时器最多晚 16.3 µs，没有漏拍。只测了定时器延迟，没有测吞吐，也没有设限值。

## 10. ADR-0038 修订文本

> **2026-12-30 修订（规则 2、7）：第二个由 DM 拉起的 VM。**
> - arm64 的 Linux profile 有 4 个槽位（`CONFIG_NR_VMS=4`）。槽位 3 是 post-launched，VMID 4，其余与槽位 2 相同，默认 pCPU 也同为 {2,3}，按时间片共享。x86 仍是 3 个槽位。
> - **上限是 2 个由 DM 拉起的 VM**，编译期决定。第三个要先裁定运行期配置（公开 ABI）；调度队列也已用满 16 项。
> - **pCPU 先占者得**（所有架构）：由 DM 拉起的 VM 从 `VM_SET_AFFINITY` 或 `VM_START` 成功起占有它的 pCPU，跨过复位，直到销毁。只创建的 VM 不挡别人。实时 VM 占有的 pCPU，后来的 VM 在 `SET_AFFINITY` 或 `START` 得到 EBUSY。返回码和 ABI 版本不变。
> - **RAM**：Service VM 默认只留 64 个 2 MB 大页，够一个 VM。第二个退回 4 KB 页，最多 32768 次映射，每次一轮广播 TLBI。要避免，先把 `nr_hugepages` 设为 128。对实时 VM 的影响见本片报告的测量。
> - **表池**（smmu profile，两个 VM 都用零散 4 KB 页的估算）：Stage-2 约 146 页，共 192；SMMU 约 154 页，共 160，且不得大于 `CONFIG_PGTABLE_POOL_PAGES`（编译期断言）。

SMMU 的数字以 A13 的变异结果为准：若 88 → 160 被撤掉，最后一条改写为限制。

## 11. 实现后的结果

- **变异**（H，`green/host-mutants.txt`）：30 个，28 个被杀。活下来的两个是次序变异：创建号在写 CREATED 之后才加一；先读创建号、后读 `lc`。窗口只有几纳秒，测试碰不到；在窗口里加 50 µs 延时后，同一个测试两个都杀。所以这两处次序靠代码里的论证，不靠测试。占有在放锁之后才记下的两个变异由 TSan 杀。
- **创建不挡别人**（H）：`vm_lifecycle_test` 让 VM2 的销毁停在 FLR 处，同时 create VM2；VM3 的 SET 和 START 必须在它放行之前返回。另有 200 轮：VM2 重新创建的每一刻，VM3 都能取得 VM2 旧的 pCPU。
- **镜像**：arm64 initramfs `ab3bd041…`，与旧钉只差 `hyper-dm`、`hsm_test`；x86 initramfs `1230a460…`，只差 `hyper-dm`（含 VM2 用的内层 initramfs）。用同一个脚本在基线上构建，得到的正是旧钉。
- **合入前怎么用新镜像**：仓库里的 sha256 已是新的，D 上的钉还是旧的，所以要给 `LINUX_INITRD=/hv/images/arm64/dmvm3-green2/initramfs.cpio.gz` 和 `X86_LINUX_INITRD=/hv/images/x86/dmvm3-green2/initramfs.cpio.gz`；`green/gates.sh` 已写好。合入后由 `green/img/swap-at-merge.sh` 换钉。
- D 门禁，第一版实现（`c4560003`，没有 rndblock）：`test-linux` 三次、`test-hsm-fuzz`、11 个 QEMU 场景、`test-x86-dm` 和 `test-x86-linux` 的 svm 与 vmx，全部通过。
- D，最终代码 `89f3470c`：双 DM 场景三次通过，两个 DM VM 都直通时用 136 个表页；板上场景用板子那份 initramfs 在 QEMU 上全部走通，含实时代价的测量步骤。
- 第 5 节要求的两个 D 变异（SMMU 池 88、旧占用规则）**没有在最终代码上重跑**：RED 在原型上都杀掉了（A13、A12 分别失败，`red/pool88-1.log`、`red/oldrule-1.log`），总架构师裁定不必重跑。所以 88 → 160 保留。
- 完整门禁，最终代码：叠合后的 `89f3470c`，58 个 QEMU 任务全部一次通过（`stack23/gate/sum`）：`make test`、30 分钟长跑、`test-linux` 三遍（含两个 DM 的场景）、hsm-fuzz 两个种子、OP-TEE `dm_tee` 与 `dm_tee_full`、ARM 场景 13 个各三遍、`test-x86-dm` 与 `test-x86-linux`（svm、vmx、关掉 posted interrupts 的 vmx）；RK3588 通用验收通过
- RK3588，第 1 次（`green/board-run/`）：**失败**。A1 通过；A2 里 VM2 的最长心跳间隔 8420 ms，门限 5 s。
- RK3588，诊断（`green/diag-run/`，先写预测）：原因在 DM 的 virtio-rnd，**比本片早**，develop 单独一个 VM2 在 QEMU 上也有。Service VM 的 CRNG 没有种子时，DM 主循环里的 `readv(/dev/urandom)` 会等；`insmod virtio-rng` 的 vCPU 停在 BLOCKED_IO。

  | 情形（板上，只有 VM2） | DM 的 `readv` | VM2 cpu1 的停顿 | cpu0 |
  |---|---|---|---|
  | CRNG 没有种子 | 8763 ms | 8820 ms，2.1 为 BLOCKED_IO | 无 |
  | 有种子 | 11 µs | 无 | 无 |

  之后两个 VM 同时做 I/O 三分钟，没有一次停顿；A1、A2、A4、A5、A12 全部通过。门限没有改。修复是单独一片（[dm-rng-seed-wait](2026-12-30-dm-rng-seed-wait.md)），先于本片合入。
- RK3588，实时代价（`dmvm3/green/board-late-run/run1.out`，代码 `89f3470c`；实时 VM2 在 pCPU3、pCPU4 上每 1 ms 一次定时器，各 10000 次；不设限值）。五种情况都没有漏拍，也没有一次超过 50 µs：

  | 情况 | 15–16 s 内创建 VM3 | pCPU3（A55）中位 / p99 / 最大，ns | pCPU4（A76）中位 / p99 / 最大，ns |
  |---|---|---|---|
  | 没有 VM3 | 0 | 1792 / 4085 / 8045 | 1463 / 1918 / 2750 |
  | 4 KB 页，不打印启动日志 | 102 | 1755 / 4461 / 14709 | 1379 / 2128 / 4504 |
  | 4 KB 页，打印启动日志 | 108 | 1753 / 4418 / 11834 | 1462 / 2419 / 4543 |
  | 2 MB 页，不打印启动日志 | 191 | 1793 / 4421 / 16335 | 1420 / 4044 / 4460 |
  | 没有 VM3，再测 | 0 | 1755 / 3877 / 7959 | 1501 / 1960 / 3879 |

  同一脚本在 QEMU 上有 VM3 时最大 28.9 ms、漏拍 28 次，原因没有查；真机没有重现。`green/board-run2` 那次没有测到，是因为 PC 端的脚本输入时不读串口，丢了输出。
- RK3588，最终（`dmvm3/green/board-run2/run1.out`，代码 `89f3470c`）：A1、A2、A4、A5、A12 全部通过；两个 VM 的心跳最长间隔启动阶段都是 110 ms。没有 VM3 时实时 VM2 的定时器延迟：pCPU3 中位数 1755 ns、p99 4085、最大 9795；pCPU4 1463、1918、2750；漏掉 0 次。有 VM3 创建时的延迟见上一条
