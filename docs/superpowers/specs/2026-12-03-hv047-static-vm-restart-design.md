# HV-047：静态 VM 的真重启（hypervisor 重新装载启动镜像）

**状态**：关卡① 通过（2026-12-03，有修改：M1 io_req、M2 ADR 例外，minor 1–7 已并入下文）；关卡② 的修改见文末。
**Linear**：H-247（HV-Extended）。**来源**：HV-045/ARM 移出（2026-12-02）；H-186 收口时并入“静态分区清零”。
**架构覆盖**：通用机制（`common/vm`、`common/sched`）+ 两个板子的配置：片 A 为 ARM，片 B 为 x86。
**排期决定**（2026-12-03，架构师）：Intel-Core 仍卡在 `/dev/kvm`，期间按项目说明从 HV-Extended 取已交付线的缺口。这是两条线上
“静态 VM 不能重启”的共同缺口（AMD-Core 收口时也记了它），不扩大任何批次。时间盒 1 天，到期即止，剩余记已知缺口。

## 问题

静态 VM（`VM_LOAD_STATIC`，ACRN 称 pre-launched）的镜像只在开机时由 QEMU 的 loader 放进它的分区：
- ARM：Image 在 `ram_pa + 0x80000`，DTB 在 `+0x2000000`，initramfs 在 `+0x4000000`；
- x86：bzImage 在 `+64 MB`，initramfs 在 `+128 MB`，`boot_params` 由 `vm_arch_create` 里的 `x86_boot_build` 在原地生成。

guest 发出 SYSTEM_RESET（ARM PSCI）或写 0xCF9（x86）之后，今天只有 `vm_guest_stop` 和一条 lifeline 事件。静态 VM 没有 DM 管，
就一直停着。即使有人 `HC_VM_RESET`，运行过的内核也已改写了自己、释放了 initramfs，原地复位起不来。

## 决定

### 1. 哪些 VM

`vm_config` 加三个通用字段，`boot_len` 为 0 的 VM（默认）行为不变：

| 字段 | 含义 |
|---|---|
| `boot_off` / `boot_len` | 分区里启动镜像所在的窗口：`[ram_pa + boot_off, ram_pa + boot_off + boot_len)` |
| `boot_copy_pa` | 这份窗口在 hypervisor 内存里的副本，guest 和其他 VM 都映射不到 |

只有 Linux profile 的 VM1 填这三项。Service VM 不填：它重启等于整个系统重启，不在本票。DM 拉起的 VM 归 DM（DM-003）。

### 2. 开机时保存

`vm_init` 在 `vm_create` 之前，把窗口拷到副本。此时 guest 还没运行，窗口里是 loader 刚放进去的原样。
- ARM：VM1 分区 `0xC0000000`，窗口 `[0, 0x5000000)`（80 MB：Image、DTB、最多 16 MB 的 initramfs），副本放 `0xD0000000`。
  EL2 的一级页表已经恒等映射到 `0xFFFFFFFF`（`el2_mmu.c` 的 L1[3]），所以不用改映射；这段物理内存不在任何 VM 的 Stage-2 里。
- x86：VM1 分区 `0x80000000`，窗口 `[64 MB, 160 MB)`（bzImage 与最多 32 MB 的 initramfs），副本放 `0x90000000`，在 QEMU
  `-m 3G` 的低端内存内、VM1 分区之外。片 B 先确认 x86 的 hypervisor 页表覆盖这段。
- `shortcut:` initramfs 超过窗口（ARM 16 MB、x86 32 MB）时，副本只保存到窗口末尾，重启后内核解不开 initramfs。镜像变大时改板子的
  窗口长度；真机（RK3588）上由引导程序把启动模块放进保留内存，那时改成直接登记模块的位置。

### 3. 触发

`vm_guest_stop(m, VM_LIFELINE_GUEST_RESET)`，且 `m->config->boot_len != 0`：
- 照常把所有 vCPU 置 OFF、发 lifeline 事件（Service VM 仍能看到这次重启；对 ADR-0037 规则 5、8 的例外写在它的 HV-047 修订里）；
- `vm_pause(m)` 成功才把这次的暂停字记进 `m->restart`（执行时暂停字必须仍是它，Service VM 恢复后再暂停也作废），并 kick 它的其他 pCPU，让它们走到安全点、确认暂停。暂停已由 Service VM 持有时不触发，
  VM 照旧停着（关卡① minor 3）。

`VM_LIFELINE_GUEST_OFF`（关机）不触发，VM 停着，与今天一样。

### 4. 执行者

执行者是 VM 的 vCPU0 所在的 pCPU，在 `sched_loop` 的安全点之后执行（`sched.c` 的 `restart_poll(pcpu, prev)`）。条件：
- `m->restart` 置位；
- `stopped(m)`：已暂停，且每个 pCPU 都确认过；
- 生命周期是 STARTED。

满足后执行 `vm_restart(m)`，全部在生命周期锁下。`vm_create` / `vm_destroy` / `vm_start` 自己取锁，所以用的是锁内版本
`create_locked` / `destroy_locked`，入队用 `sched_enqueue`（不是 `sched_vm_start`）：
1. `vm_destroy` 的同一套拆除：Stage-2、VMID、ptdev、IOMMU、vCPU、vuart、DM 线；
2. 先把副本拷回窗口，再把窗口以外清零（H-186 静态部分；少清一段，关中断时间短约四分之一）；
3. 然后 `cpu_arch_dcache_clean` 整个分区：ARM 的 guest 关着 MMU 启动，读的是内存而不是缓存；
4. `vm_create`：x86 在这里重建 `boot_params`，ARM 重建 Stage-2 与 vGIC 分发器；
5. `vm_start` 并把 vCPU0 入队；
6. 清 `m->restart`。

不用 `vm_reset`：reset 保留 vGIC 分发器 / 重分发器的仿真状态和 MEM_REGION 改过的 Stage-2（ADR-0037 规则 7），而真重启要回到
开机状态。x86 的 `boot_params` 也只在 create 里生成。

**等待确认时不睡**：执行者所在的 pCPU 如果队列空了，`sched_idle_may_sleep` 在本 pCPU 有待执行的重启时返回 false。这样它不会在
WFI 里错过别的 pCPU 的确认，忙等的时间只是别的 pCPU 走到安全点的那一小段。

**执行者的 `prev`**：重启的 VM 的 vCPU 如果是本 pCPU 的 `prev`，`restart_poll` 返回真，循环把 `prev` 置空，下一次选到别的
vCPU 时不会把旧硬件状态存进新的 vCPU（关卡① minor 2）。

**io_req**（关卡① M1）：重启释放所有槽位。等槽位都空闲再重启不可行：没有消费者时 PENDING 永远不会走完，执行者会一直空转。
改成在完成一侧处理：`HC_IO_REQ_DONE` 的 vCPU 不在 RUNNING、也没有等待者时，释放已 COMPLETE 的槽并返回 ENODEV，HSM 丢弃它。

**启动检查**（关卡① minor 5）：`vm_boot_image_ok` 要求窗口在 VM 自己的 RAM 里、副本不与任何静态 VM 的 RAM 重叠；
DM 拉起的 VM 用 Service VM 的 RAM，peer 窗口映射的是静态 VM 的 RAM，所以这一条就够。DRAM 与 EL2 映射的范围由板子保证。

**竞争**：
- Service VM 在执行之前 `HC_VM_RESET` / `HC_VM_DESTROY` / `HC_VM_RESUME` 了这个 VM：reset、destroy 成功时在生命周期锁下清
  `m->restart`；resume 不用改，执行者在锁下看到 VM 已不在暂停就放弃并清标志。重启以 Service VM 的决定为准。
- 重启失败（destroy 失败，或 create 时池子用完）：标志照样清掉，打印原因；create 失败时槽位留在 EMPTY，与开机失败一样。
- 执行时 Service VM 的 hypercall 在生命周期锁上等待。

```mermaid
sequenceDiagram
    participant G as VM1 vCPU（pCPU1）
    participant P1 as pCPU1 sched_loop
    participant P0 as pCPU0 sched_loop（VM1 vCPU0 的 pCPU）
    participant L as vm_lifecycle
    G->>L: SYSTEM_RESET → vm_guest_stop(GUEST_RESET)
    L->>L: vCPU 全部 OFF，lifeline 事件
    L->>L: vm_pause，restart = 暂停字，kick pCPU0
    P1->>P1: 安全点：确认暂停
    P0->>P0: 安全点：确认暂停
    P0->>L: restart_poll → vm_restart：stopped(VM1)
    L->>L: 拆除 → 拷回窗口 → 窗口以外清零 → dcache clean → create → start
    P0->>P0: 取到 VM1 vCPU0，从入口重新启动
```

## 设计模式

- **选用**：
  - 重启由已有的生命周期操作组合而成（destroy、create、start 的内部步骤），不增加新的 arch 钩子；
  - 执行用“请求标志 + 安全点轮询”，与暂停协议同一形态，对应 ACRN 的 `make_shutdown_vm_request` 加 idle 线程。
  - 唯一新增的 arch 钩子是 `cpu_arch_dcache_clean`：缓存维护本来就是架构相关的（ARM 必须，x86 空实现）。
- **放弃**：
  - Command 队列或延迟工作框架：今天只有这一个使用方；
  - QEMU loader 再放一份原始副本：改动量相当，但布局要写进两个运行脚本，而不是 `board.h`；
  - 由 Service VM 驱动重启（create 时为 `boot_len` VM 重新装载，Service VM 里的代理负责暂停 / destroy / create / start）：
    能保住 ADR-0037 规则 5 和 HSM 的检查，但 pre-launched VM 不该依赖 Service VM 才能重启；
  - 新增 `vm_arch_reload` 钩子：x86 的 `boot_params` 已在 create 里生成，ARM 只需要缓存维护。

## 测试

- **host**（`vm_lifecycle_test`）：
  - 带 `boot_len` 的 VM 发 GUEST_RESET：置 restart、暂停；GUEST_OFF 不置；
  - 没有 `boot_len` 的 VM：不置；
  - `vm_restart`：未全部确认时不执行；确认后执行一次，分区为零、窗口等于副本，状态回到 STARTED，restart 已清；
  - Service VM 先 reset 或 destroy：restart 被清，poll 什么也不做；
  - 不是 vCPU0 所在的 pCPU：不执行。
- **QEMU**：
  - `make test-linux`：VM1 的 shell 里执行 `reboot`，等它重新进入 shell，再做一次控制台回显（片 A）；
  - `make test-x86-linux`：同样的步骤（片 B）。
- **变异**：不拷回窗口时 VM1 起不来；不清零时 host-test 失败；执行者在全部确认之前执行时 host-test 失败。

## 已知限制

- 执行者在 EL2 里屏蔽中断，拷回 80–96 MB、清零其余部分（TCG 上约 1 s）。其他 pCPU 上对这个 VM 的生命周期 hypercall 与
  `HC_IO_REQ_DONE` 在生命周期锁上同样关中断自旋。这段时间同一 pCPU 上的其他 vCPU 停顿：ARM 的 VM1
  与 Service VM 共用 pCPU0，Service VM 会卡一下。`shortcut:` 重启不频繁；分区变大或有实时 VM 时，改成分段执行、段间让出 pCPU。
- 用 hypercall 做的直通绑定随 destroy 释放，create 只恢复配置表里的（x86 `x86_vm_pt_assign`）。静态 VM 没有 DM 管，这样够用。
- Service VM 自己的重启不在本票。

## 分片

- **片 A**：通用机制 + ARM 板子配置 + `test-linux` 的 VM1 重启步骤，约半天。
- **片 B**：x86 板子配置 + `test-x86-linux` 的 VM1 重启步骤，约半天。

## 关卡② 记录（2026-12-03，R3）

结论“需修改”：1 major、9 minor，没有正确性阻断项。全部在合入前处理：
- major：`sched_test` 加 `restart_case`，用真的调度循环重启 VM1，断言旧 `prev` 不被 put、vCPU0 入队、窗口恢复；
  vCPU0 在别的 pCPU 上的 VM 不在本 pCPU 重启、也不阻止本 pCPU 睡眠。两个变异（去掉忘记 `prev`、去掉 pCPU 过滤）都失败。
- 请求记暂停字（minor 1），`restart` 的读写全部原子（2），Service VM 配了启动镜像 `vm_init` 停机（3），
  注释与 ABI 说明（4），文档顺序（5、6），两个 gate 对重启后的 shell 与内核日志的检查（7），PROCESSING 槽的单测（8），
  永远等不到确认时的 `shortcut:`（9）。
- 记为已知缺口：TCG 不模拟缓存，去掉 `cpu_arch_dcache_clean` 所有 gate 仍通过，ARM 缓存维护要到真机（RK3588）验证；
  开机快照假设引导程序已把镜像清到 PoC。
