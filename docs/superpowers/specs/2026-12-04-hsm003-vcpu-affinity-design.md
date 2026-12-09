# HSM-003：vCPU 亲和与实时 VM 独占 pCPU

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。
**Linear**：H-118（HSM-003）。
**架构覆盖**：通用。hypervisor 的校验、配置副本和调度点都在 `common/`，HSM、DM 两个 arch 共用。gate 覆盖 arm64（`make test-linux`）
和 AMD（`make test-x86-linux`）。
**ABI**：1.8，接在 H-151 的 1.7（develop `85bf9f4`）之后；hypervisor、HSM 各只有一处 minor，测试期望集中在 `run_linux_xvm_test.ABI`。
**号码**：`HC_VM_SET_AFFINITY = HC_NR(HC_MOD_VM, 7)`，ioctl 28。H-151 的 26/27 和 `HC_MOD_DEV 5` 没有占用。
**风险**：R2。改了调度循环（RT 不设量子）、VM 生命周期（配置副本，start 时再查一次），ABI 追加一个调用。

## 现状（`grep -rn "vcpu_pcpu" hypervisor`、`grep -n "slice_arm" hypervisor/common/sched/sched.c` 核实）

- 亲和只在 `vm_configs[]` 里（`vcpu_pcpu`），是 const 静态表。调度器、vGIC、vPSCI、x86 vintr、ptdev 路由等约 25 处读
  `m->config->vcpu_pcpu`。
- post-launched 槽（ADR-0038）只有 VM2。arm64：VM0、VM1 都在 {0,1}，VM2 默认 {2,3}。x86：VM0 {0,1}，VM1 {2,3}，VM2 {4,5}。
- 调度器（HV-003，ADR-0018/0021）：每个 pCPU 一条队列，`sched_loop` 每次进入 vCPU 前 `slice_arm()` 设 10 ms 量子。
  HV-034：arm64 上 pCPU 只有一个 vCPU 时 guest 的 WFI 不陷入。
- 没有“调度事件”trace，只有退出、物理中断和 hypercall 三种（HV-032）。

## 决定

### D1 ABI：一个 hypercall，参数按字节放 pCPU

`HC_VM_SET_AFFINITY(vmid, pcpus, nr_vcpus, flags)`，只有 Service VM 能调用（`HC_ROLE_SERVICE`）：

- `pcpus` 的第 i 个字节是 vCPU i 的**逻辑 pCPU 号**（hypervisor 的 pCPU 下标，不是 MPIDR / APIC ID），超出 `nr_vcpus` 的字节必须是 0。
- `nr_vcpus` 必须等于 VM 的 vCPU 数，所以以后 vCPU 变多时，旧 DM 会被明确拒绝，而不是只设了一半。
- `flags` 除 `HC_AFFINITY_RT` 以外必须是 0。

错误码：

| 码 | 情况 |
|---|---|
| `EPERM` | 调用方不是 Service VM；目标是静态 VM |
| `EINVAL` | 目标不是 CREATED（EMPTY 或已经 start），或者是调用方自己；格式不对；pCPU ≥ `NR_CPUS`；RT 但两个 vCPU 在同一个 pCPU |
| `EBUSY` | 用到 Service VM 的 pCPU；用到某个 RT VM 的 pCPU；RT 且所选 pCPU 上有任何别的 VM |
| `ENODEV` | 没有这个 VM |

`HC_VM_QUERY` 的返回字加 bit 48 = RT（H-156 要用，这里只负责能查到）。HSM 透传：
`HV_HSM_IOCTL_VM_SET_AFFINITY`（`_IOW('H', 28, struct hv_hsm_vm_affinity)`，结构 24 字节，有显式 pad，pad 必须是 0）、
`HV_HSM_VM_QUERY_RT()`。DM 用 ACRN 的选项名：`--cpu_affinity 3,2 [--rtvm]`，只对它自己启动的 VM（`--kernel`）有效。
在 `vm_create` 之后、装内存之前调用；HSM 低于 1.8 时报 `ENOSYS`，失败就 destroy。成功后打印
`dm: vm2 affinity 3,2, real-time`，这里的 RT 取自 query 而不是命令行。

### D2 动态亲和仍是“VM 配置”：post-launched VM 用一份可写副本

架构师的要求是只有一条代码路径。所以动态亲和不新开表，直接写进 VM 的配置：`create_locked` 给 post-launched VM 拷一份
`vm_configs[id]` 到 `launch_cfg[id]`，`m->config` 指向它；`vm_set_affinity` 改副本里的 `vcpu_pcpu` 和 `rt`。
约 25 个读的地方一处不改。

- create 每次重新拷，所以 destroy 后再 create 回到板级默认，不会沿用上一个 DM 的设置。
- reset（回到 CREATED，ADR-0037）不重拷，guest 重启后亲和和 RT 都保留；DM 也可以在 reset 后、再次 start 前修改。
- x86 有两处按指针比较 `cfg == &vm_configs[id]`（`pci_pt_check` 的入口、SVM 的 ASID 唯一性检查），改成按 VM id 比较。
  副本的 `arch` 和静态表一样，结果不变。
- 改完副本后调用 `ptdev_reset_vm(m)`（HV-048），让已经绑定的直通线按新亲和重新路由。锁序和 reset 一样：先 lifecycle，再 ptdev。

### D3 校验：设置时查，start 时再查一次

`affinity_check(m, pcpu, rt)` 先检查范围和 RT 的自身重复，然后遍历其他 VM。静态 VM 一律算占用（它的钉选是板级的，跑没跑都算）；
post-launched VM 除非是 EMPTY 也算。命中以下任一情况就返回 `EBUSY`：对方是 Service VM、对方是 RT、或者自己要 RT。
非 RT VM 可以和非 RT 的静态 VM 共用 pCPU，这是现有的时间片行为，不变。

架构师说的“hypervisor/Service VM 独占的 pCPU”，这里理解为 Service VM 的 pCPU：没有哪个 pCPU 只属于 hypervisor，pCPU0 是 VM0 的。
所以 DM 启动的 VM 都不能放到 Service VM 的 pCPU 上，RT 和非 RT 都一样。

两个动态 VM 可能交错执行：A 设了亲和，B 又 create 在 A 的 pCPU 上（create 回到默认值）。所以 `vm_start` 对 post-launched VM
再查一次，冲突就返回 `EBUSY`，VM 仍是 CREATED。整个检查加修改由 `affinity_lock` 串行，它在任何 `lc_lock` 之前拿。
今天只有 VM2 一个动态槽，“与已有 RT VM 冲突”在 gate 上走不到，只有 host 测试覆盖（`vm_lifecycle_test` 里的 VM3）。

### D4 RT 语义与调度接缝：同一个调度器，只是不设量子

RT VM 的每个 vCPU 独占一个 pCPU，所以这个 pCPU 的队列里只有它自己。由 D3 保证：其他 vCPU 进不来。
`sched_loop` 在进入 vCPU 前原本无条件 `slice_arm(pcpu)`，现在改成 `if (!v->owner->config->rt) slice_arm(pcpu);`。
不新增调度器，也不用策略对象。

和 ACRN 的对比：ACRN 的 RTVM 靠 `sched_noop`（partition 模式或 `cpu_affinity` 独占）加 LAPIC 直通，pCPU 上根本没有调度器。
这里保留同一个 `sched_loop`，因为暂停 / 复位 / 下电 / kick 的安全点（HV-004、HV-047）都在里面，换掉要把这些都重新实现一遍。
效果相同：pCPU 上只有这一个 vCPU，没有 10 ms 抢占。还不一样的地方是：中断仍然先到 EL2（没有直通）；空闲时 arm64 的 WFI
仍按 HV-034 不陷入，x86 的 HLT 仍陷入并阻塞。延迟上的保证（LAPIC/GIC 直通、关 tick）属于 H-156 及以后，不在本票。

**换了亲和的重建会留下过期的 `prev`**。`sched_loop` 的局部变量 `prev` 是这个 pCPU 上一次运行的 vCPU。
VM 销毁后再 create，新的亲和可能把同一个 `struct vcpu` 钉到另一个 pCPU 上，并且已经在那里运行。旧 pCPU 醒来时仍然把它当作
`prev`，会走 RUNNING 快速路径再进入它（同一个 vCPU 同时在两个 pCPU 上跑），或者在切走时 put 它。
x86 gate 第一次跑就碰到了：RT 的 VM2 用 {5,4} 跑完，第二次用默认 {4,5} 启动，vCPU1 起不来（`CPU1 failed to report alive state`）。
修法：循环每轮开头检查 `prev` 是否还钉在本 pCPU，不是就忘掉它（`prev = NULL`），不保存也不恢复，和 HV-047 重启时的处理一样。
这台硬件上留着的是已销毁的那个化身的状态。`sched_test` 的 `moved_case` 覆盖了这个情况，去掉这个检查测试就失败。
idle pCPU 的 `cur_vcpu` 也可能指着这样的 vCPU。这个问题本来就有（销毁的 VM 也会这样），arm64 只在 kick 时给它的 HCR 加 TWI，
这次没改。

已知边界：如果 pCPU 上一个驻留者留下了没到期的量子，RT vCPU 第一次进入后最多被它抢占一次。gate 里 RT pCPU 之前没人跑过，
没碰到这个情况。

### D5 证据：调度 trace 事件

新增 `TRACE_SCHED_NEXT`（0x20，借用 ACRN 的号）。`sched_loop` 每次挑中 vCPU 并进入时记一条：`e` = vmid，
`f` = vCPU 下标，如果上一个 vCPU 是被抢占下来的（量子到期，或者为了确认暂停）再或上 `TRACE_SCHED_PREEMPTED`（0x100）。
ACRN 的负载是两个 vCPU 的名字（`TRACE_16STR`），这里不用。`trace_format.py` 认识这个事件。gate 用 od + awk 按
（pCPU、vmid、f）计数（`SCHED_PICKS`），两个 gate 共用。

### GoF 检查

- **Strategy**（把 RT 做成另一个调度策略）：放弃。调度器没有策略接缝（ACRN 有 `sched_ops`，这里没有）。为一个“不设量子”的
  分支引入函数指针表，属于 CLAUDE.md 说的“为了用模式而加间接层”。
- **Prototype**（D2 的配置副本）：实际用到了。create 时从板级原型拷一份可写配置，读的一方不变。没有引入新结构，只是一个静态数组。
- **Template Method**：`affinity_check` 被 set 和 start 两处共用，不是模式，就是一个函数。

## 时序

```mermaid
sequenceDiagram
    participant DM as hyper-dm（VM0 用户态）
    participant H as hsm.ko
    participant HC as hypercall.c
    participant L as vm_lifecycle（affinity_lock → lc_lock）
    participant S as sched_loop（pCPU3）
    DM->>H: VM_CREATE(2)
    H->>HC: HC_VM_CREATE
    HC->>L: vm_create：launch_cfg[2] = vm_configs[2]
    DM->>H: VM_SET_AFFINITY{vmid 2, pcpus 0x0203, nr 2, RT}
    H->>HC: HC_VM_SET_AFFINITY(2, 0x0203, 2, 1)
    HC->>L: vm_set_affinity：CREATED？affinity_check
    L->>L: 写 launch_cfg[2].vcpu_pcpu = {3,2}，rt = 1；ptdev_reset_vm
    L-->>DM: 0（VM_QUERY bit 48 = 1）
    DM->>H: VM_RAM…，VM_START
    HC->>L: vm_start：再 affinity_check → STARTED
    S->>S: 选中 vm2 vCPU0：rt，不设量子；TRACE_SCHED_NEXT(2, 0)
```

```mermaid
classDiagram
    class vm {
      +const vm_config* config
      +lc
    }
    class vm_config {
      +u8 vcpu_pcpu[VCPUS_PER_VM]
      +bool rt
    }
    class vm_configs {
      <<const 板级表>>
    }
    class launch_cfg {
      <<post-launched 的可写副本>>
    }
    vm --> vm_config : m->config
    vm_configs ..|> vm_config
    launch_cfg ..|> vm_config
    launch_cfg ..> vm_configs : create 时拷贝
```

## 测试

- host（`make host-test`）：
  - `vm_lifecycle_test` 的 `affinity_case`（4 个 VM，两个 post-launched）覆盖各错误码、拒绝时无副作用、副本与复原、
    非 RT 共享、RT 与静态 VM 冲突、两个动态 VM 互相冲突（设置时和 start 时两个方向）、start 之后拒绝。
  - `hypercall_test` 覆盖角色、静态目标、自己、格式检查、成功路径、query 的 RT 位，以及版本 1.8。
  - `sched_test` 的 `rt_case` 检查 RT vCPU 两次进入都没有设定时器；`moved_case` 检查 vCPU 被钉到别处后，
    本 pCPU 不再让出、保存或重新进入它。
  - `vmmapi_test` 检查 `--cpu_affinity` 的解析（11 种格式错误不会到达 HSM，低于 1.8 返回 `ENOSYS`）。
- SVM `hcall` 场景：期望版本 1.8。
- arm64 Linux gate：
  - 在 VM2 EMPTY / CREATED 状态下测负例：`3,2`（EMPTY，-22）、`2,4` -22、`2,2rt` -22、`1,2rt` -16、`0,3` -16。
  - 正例：`2,3` 0:rt0、`3,2rt` 0:rt1。静态 VM1 是 -1，VM1 作为调用方是 -1。
  - 用 `--cpu_affinity 3,2 --rtvm` 启动 VM2。从 create 之前到 VM2 进入 shell，收集器一直占着 pCPU2/3 的 trace。
    要求：pCPU3 上只出现 (vm2, vCPU0)，pCPU2 上只出现 (vm2, vCPU1)，都没有 PREEMPTED，缓冲没有满过。
  - VM2 运行时再设亲和是 -22。
  - HSM-011 的 2 s 窗口：事件集合多了 0x20；对照组 pCPU0 上 VM0 和 VM1 都出现，pCPU2/3 仍只有 VM2 自己。
  - DM 日志里有且只有一行 `dm: vm2 affinity 3,2, real-time`。
- AMD Linux gate：负例为 `5,4`（EMPTY）、`4,6`、`4,4rt`、`1,4`、`3,4rt`（RT 不能挨着静态 VM1）；正例 `3,4` 0:rt0（非 RT 可以）、
  `5,4rt`；静态目标 -1。用 `--cpu_affinity 5,4 --rtvm` 启动，pCPU5/4 的检查同 arm64，对照组是 pCPU0 上的 VM0。

## 结果

先在 develop `ea0588c` 上跑完全部 gate 和变异（TCG，`/dev/kvm` 不可用），用本票镜像。下表是 rebase 到 develop `85bf9f4`（H-151，ABI 1.7）
之后，用重建的镜像重新跑的结果。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0（`vm_lifecycle` 432、`hypercall` 281、`scheduler` 158、`vmmapi` 71 条断言） |
| `make` / `make dm` / `make -s dm-x86` | 0 / 0 / 0；镜像里的 `/bin/hyper-dm` 与 `hyper-dm-x86` 逐字节相同 |
| `make test` | 0，`ALL PASS`（`FAIL: service reported quiescence FAIL` 是故意的负例） |
| `make test-linux`（本票 initramfs） | 0，`Linux XVM PASS` |
| `make test-x86` | 0，9 个 PASS |
| `make test-x86-linux`（本票镜像） | 0，`x86 Linux PASS` |
| `make test-x86-dm`（同一镜像） | 0，`x86 DM PASS` |

证据行：

- arm64：`HSM-003/ARM: real-time VM2 at its shell; picks on pCPU3 only vm2 vCPU0 (210), on pCPU2 only vm2 vCPU1 (9), none preempted, ...; refusals 2,4=-22 2,2rt=-22 1,2rt=-16 0,3=-16, 3,2=-22 before create, 2,3=-1 static, 2,3=-22 started`
- arm64 对照：`control pCPU0 in 2 s: vm0 vcpu 0x0 x21658, vm1 vcpu 0x0 x21659`；HSM-011 窗口里 pCPU2/3 各 1274 条。
- AMD：`HSM-003/AMD: real-time VM2 up; picks on pCPU5 only vm2 vCPU0 (4519), on pCPU4 only vm2 vCPU1 (4224), none preempted, ...; refusals 4,6=-22 4,4rt=-22 1,4=-16 3,4rt=-16 3,4=0:rt0, 5,4=-22 before create, 4,5=-1 static, 4,5=-22 started`

跑的过程中的两次失败：

1. arm64 第一次：HSM-011 要求每个 pCPU 至少 64 条记录，RT 的 pCPU2 两秒只有 12 条（没有量子，空闲 vCPU 的 WFI 不陷入）。
   改法：采样窗口里 VM2 两个 vCPU 各跑一个空转循环，guest tick 一直有，定时器退出就有了。
2. x86：第二次启动 VM2（默认亲和）时 vCPU1 起不来，原因是 D4 里写的过期 `prev`。改了 `sched_loop`，补了 `moved_case`。
   另外，`vmop create` 在 x86 上会打印 `SVM: launching`，夹在命令输出里，gate 只保留 `HSM: ` 开头的行。
3. rebase 之后 `make test` 的 `test-qemu-sbuf` 失败：这个 SVM 场景只认三种 trace 事件，而 VM 在 pCPU0 上被重新挑选时会多出 0x20。
   场景改为也接受 `TRACE_SCHED_NEXT`。rebase 之前没有碰到，因为窗口里没有发生挑选，这取决于时序。
4. rebase 之后 `make test-x86-dm` 失败过一次：VM2 的 hvc0 回显已经到了，但命令的结束标记没回来（串口丢字节）。没有改代码，重跑通过，
   日志留在交接里。

**变异**（只改一处源文件，在锁下跑对应的 gate，跑完恢复，恢复后逐字节比对）：

| 变异 | gate | 抓住它的断言 |
|---|---|---|
| `sched_loop` 对 RT 也设量子 | `make test-linux`，退出码 2 | RT pCPU 出现带 PREEMPTED 的挑选：`{2: {(2,2,1): 1, (2,2,257): 105}, 3: {(3,2,0): 218, (3,2,256): 110}}` |
| `vm_set_affinity` 返回成功但不写 `vcpu_pcpu` | `make test-x86-linux`，退出码 2 | 归属错误：`{4: {(4,2,0): 5467}, 5: {(5,2,1): 5289}}` |
| host：去掉 Service VM 检查、去掉 start 时的复查、去掉过期 `prev` 检查、对 RT 也设量子 | `vm_lifecycle_test` / `sched_test` | 都失败（Service VM 冲突、start 冲突、`moved_case`、`rt_case`） |

**镜像**（私有输出目录，合入后由架构师装上）：

| 文件 | sha256 |
|---|---|
| arm64 `~/Music/virtual/linux-build-h118/initramfs.cpio.gz`（H-151 的 `d21903b4…` 换掉 `hsm.ko`、`hsm_test`、`hyper-dm`） | `440578e06f08b8eb813cde6201264997cb7b7a8331925a2fbcac48be058ba760` |
| x86 `~/Music/virtual/x86-linux-gate-h118/bzImage`（`build.sh`，内核配置不变） | `a845bd6de06bf6f32cda445f4566f5df03662b4c9b934c3a75e1d2e14a8d772d` |
| x86 `~/Music/virtual/x86-linux-gate-h118/initramfs.cpio.gz` | `5d47a3aab6f02f4368aaf34aa83c1e49b82756bb086e449e39316886f116f466` |

## 没做的

- H-156（RT 的延迟保证：中断直通、关 tick、query 之外的用途）不做。
- 多个动态槽的 gate：今天只有一个 post-launched 槽，“与已有 RT VM 冲突”只有 host 测试。
- x86 上 VM1 作为调用方的负例：x86 的 VM1 不加载 HSM，所以由 arm64 gate 和 host 测试覆盖。
- 上一个驻留者留下的量子最多抢占 RT vCPU 一次（D4），没有修。要等出现“RT pCPU 先给别人用过”的场景（多动态槽）再处理。
