# 静态 VM 重启：RAM 分块写回

日期：2026-12-13 · 架构：通用（`hypervisor/common/`；ARM 门禁验证，x86 共用） · 范围：`vm_lifecycle.c`、`sched.c`

- 来源：`vm_lifecycle.c` 中 `vm_restart` 的 `shortcut:`（“done in one go with IRQs masked (about 1 s for 256 MB on TCG), stalling this pCPU's other vCPUs”）；ADR-0037 HV-047 修订（静态 VM 由 hypervisor 自己重启）
- 风险：R2（VM 生命周期与调度循环；guest 可见的只有重启变慢、同核 vCPU 不再被卡住）
- 时间盒：1 天
- 状态：已完成

## 背景与决定

配置了 `boot_len` 的静态 VM（QEMU 上是 VM1，256 MB）自己 reset 时，由它 vCPU0 所在的 pCPU 在调度循环里执行
`vm_restart`：destroy，拷回 80 MB 启动窗口，其余清零，clean 到 PoC，再 create。这些都在调度循环里一次做完，
EL2 关着中断，TCG 上约 1 s。

QEMU `linux` 构型里 VM1 的 vCPU0 和 Service VM 的 vCPU0 都在 pCPU0 上（两者 `vcpu_pcpu` 都是 `{0, 1}`）。
VM1 每重启一次，Service VM 的 CPU0 就整整停 1 s：它的 DM、HSM 消费者、串口全部停住，时间片调度在这 1 s
里不起作用。实测（门禁里 Service VM CPU0 上跑一个忙循环，记录相邻两次读 `/proc/uptime` 的最大间隔）见“验证”。

决定（2026-12-13）：RAM 按时间预算分批写回：每轮调度循环以 64 KB 为一步，做到约 2 ms 就返回，
批与批之间照常调度。

为什么用时间预算而不是固定块大小：第一版每轮固定写 2 MB，门禁里 Service VM 的 CPU0 仍然停了 1080 ms。
诊断显示 128 块合计 4.3–4.9 s，但最慢的一块就要 1.05–1.18 s，destroy 和 create 各只要约 1 ms。慢的是重写
VM1 内核代码所在的那几块：TCG 已经翻译过这些页上的代码，往这些页写入会走失效翻译块的慢路径。
单步的代价不固定，只有按时间切才能保证每轮的上限。真机上没有这个效应，每轮能在 2 ms 内做更多步。

## 设计

设计模式：状态机（GoF State 的最简形态，一个计数器）。`vm_restart` 已经是调度循环反复轮询的步进函数
（未确认时返回 EBUSY），分块只是给它加一个“写回中”状态，不新建线程、工作队列或回调。考虑过的
Command/工作队列（把写回作为延迟任务排队）：本工程没有这类设施，为一处用途引入不划算，放弃。

- `struct vm` 新增 `scrub_left`：还要写回的字节数，0 表示没有在写回。
- `vm_restart`：
  - `scrub_left == 0` 时与原来相同：检查请求和暂停字，确认各 pCPU 已停。先把 `scrub_left` 置为内存大小，
    再 `destroy_locked`（它清掉请求字），失败则把 `scrub_left` 清回 0；成功则立即做第一批。
  - `scrub_left != 0` 时只做下一批（`scrub_step`）。
  - `scrub_step` 在 `lc_lock` 下一步步调用 `scrub_chunk`，直到写完或用掉 `VM_SCRUB_BUDGET_US`（2 ms，按
    `cpu_arch_now` 计）。每步只映射这 `VM_SCRUB_CHUNK`（64 KB），按启动窗口边界切成“拷回”和“清零”两段，
    clean 后解除映射。
  - 全部写完才 `create_locked`，并置 STARTED、vCPU0 RUNNABLE，最后才把 `scrub_left` 清 0。中间各批返回
    EBUSY，调度循环接着调度别的 vCPU。`scrub_left` 在请求字清掉之前置上、在 vCPU0 RUNNABLE 之后清掉，
    所以从头到尾 `vm_all_off` 都看得到这个 VM 开着。
  - 映射失败时 `scrub_left` 归 0，返回 EINVAL，VM 留在 EMPTY，与原来“映射不了就不重建”一致。
- 写回期间 VM 是 EMPTY（destroy 已经做完：设备已静默、IOMMU 已释放，DMA 写不进来）：
  - `vm_create` 在 `scrub_left != 0` 时返回 EBUSY，Service VM 不能在写了一半的 RAM 上建 VM。
  - `destroy` / `reset` 返回 EBUSY（不是 EMPTY 通常的 EINVAL）：Service VM 重试，等重建完成后作用在新 VM 上。
    原来整个重启在一次持锁里完成，destroy 要么让请求作废（规则 4“Service VM 优先”），要么等锁然后销毁重建好的
    VM，不会丢；如果写回期间回 EINVAL，Service VM 会以为 VM 已经没了，随后它又自己起来（关卡② M1）。
  - `vm_all_off` 把写回中的 VM 当作开着：其他 VM 都关机时不会关掉整个平台。
  - 其他按生命周期状态把关的调用照 EMPTY 回答：pause/resume（要求 STARTED）、MEM_REGION、ptdev 分配、
    irq throttle 返回 EINVAL，VM_QUERY 报告 EMPTY。原来重建在一次持锁里完成，这些调用会等锁然后看到 STARTED。
    静态 VM 没有设备模型，只有 Service VM 的工具会碰它，所以不另加 EBUSY 路径，记为已知行为（关卡② 复审 minor）。
- `sched.c`：`restart_pending`（空闲时不睡，继续轮询）和 `restart_poll` 在 `restart` 或 `scrub_left`
  非 0 时都会处理这个 VM。
- 步长 `VM_SCRUB_CHUNK` 默认 64 KB，可用 `-D` 覆盖，host 测试用小步覆盖跨窗口边界的切分。
- 代价：Service VM 的 vCPU0 一直忙时，每个 10 ms 时间片之后才轮到一批 2 ms，VM1 的重启约慢到原来的 6 倍；
  ~~Service VM 空闲时调度循环连续轮询，几乎不变慢。~~（2026-12-26 补：不成立。pCPU 上只剩空闲的 Service VM 时，它的 wfi 不陷入，循环同样每个时间片才回来一次，TCG 上 VM1 要 18–26 s。现在欠着写回时 wfi 陷入，空闲时 4–9 s，见 [空闲的邻居](2026-12-26-reboot-scrub-idle-neighbour.md)。）重启的 VM 本来就停着，用它的速度换同核 vCPU 的延迟。

## 验证

- host：
  - `vm_lifecycle_test`（步长 640 字节，假时钟每步 1 ms，所以每次调用 2 步；4096 字节 RAM，启动窗口
    [1024, 1536) 跨在前两次调用上）：前 3 次调用返回 EBUSY，期间 VM 是 EMPTY、请求字已清，按批检查内容；
    期间 `create`、`destroy`、`reset` 都返回 EBUSY；第 4 次返回 OK，create 发生时 `scrub_left` 仍非 0。clean 按顺序
    覆盖整个 RAM。映射在中途失败时请求被丢弃，没写到的部分保持原样。rebuild 失败（ENOMEM）在写回完成后报告。
    写回中的 VM 让 `vm_all_off` 返回 false。
  - `sched_test` `restart_case`（步长 8 字节，每步 1 tick、预算 2 tick，64 字节 RAM）：VM1 的 4 批之间，
    同一 pCPU 上的 A 被调度了 3 次；队列空、`scrub_left` 非 0 时 `sched_idle_may_sleep` 为假（不进 WFI）。
    `fake_arch` 的 `fake_map_ticks` 让每次映射推进假时钟，默认 0，别的测试不受影响。
  - 变异（每个单独施加，都编译通过并被测试抓到）：不看预算（一次写完）、每次只做一步、不按窗口切分、
    写回中允许 create、写回中 destroy/reset 回 EINVAL、create 之前就清 `scrub_left`、`vm_all_off` 不看写回、
    `restart_poll` 不看写回、空闲判断不看写回、映射失败不清 `scrub_left`。
- QEMU `make test-linux`：VM1 `reboot -f` 期间，Service VM 在 CPU0 上（`taskset 1`）跑忙循环，记录相邻两次读
  `/proc/uptime` 的最大间隔，断言小于 400 ms。实测（D 上 TCG）：develop 上 4820 ms（断言失败），固定 2 MB 一块的第一版 1080 ms，本切片 70 ms（最长一次调用约
  70 ms，是一步 64 KB 落在内核代码页上）。CPU0 被这样占满时，VM1 从 `reboot -f` 到 shell 回来约 24 s。
- 全部门禁（`gates.sh`）：见 Jira 评论。

已知限制：每步 64 KB 各做一次映射和解除映射（arm64 上一次广播 TLBI），256 MB 共 4096 次，代码里有 `shortcut:`；
真机上若明显，改成每批只映射一次。x86 上定时器校准失败时频率为 0，预算为 0，每次调用只做一步，仍能前进。

## 不做

- 不改 destroy 的顺序，不在 destroy 之前写回：先 destroy 才能保证直通设备已经停止 DMA。
- 不把写回挪到其他 pCPU，也不做后台线程：重启的 VM 本来就停着，慢一点没有关系。
- 不改 x86 的 reset 路径：它共用这段代码，x86 门禁只验证不回退。
