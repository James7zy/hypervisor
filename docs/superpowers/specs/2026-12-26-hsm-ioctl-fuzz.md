# hsm.ko 用户态接口的随机测试

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

Guest 侧入口、DM 的 Guest 输入、hypercall 参数都做过随机测试。还剩一道边界没有：用户态（DM）进 Service VM 内核的 `hsm.ko`，
包括 ioctl、mmap、poll、eventfd 绑定、fd 关闭和进程被杀。DM 直接处理 Guest 输入，一旦被攻破，这里就是下一道防线。

不得出现：内核越界或释放后使用、引用与 pin 住的页泄漏、死锁、一个 fd 动到另一个 fd 的 VM、模块无法卸载。

## 方案（RED 核实后定稿）

- 先通读：每个 ioctl 的参数、复制次数、锁、引用、错误路径、与关闭和 VM 销毁的并发；
- 随机测试：优先在 QEMU 的真实内核里由用户态小程序按种子随机调用（多线程、随机关闭），内核若有 KASAN / lockdep 则打开；镜像里没有就说明代价；
- host 侧只在现有测试已能编译模块代码时才加；
- 发现的缺陷在同一片修复，牵涉面大的记成已知缺口。

结果：门禁内核没有 KASAN / lockdep，另建了 debug 内核（见下）。host 测试只编译 `hsm_ioeventfd.h` 的规则，不编译 `hsm_main.c`，所以 host 侧没有加测试。

时间盒：RED 一轮、修复一轮、评审补充一轮。

## 验证

ARM 与 x86 的 Linux / DM 门禁；RK3588 回归。改动 `hsm.ko` 会换门禁镜像。

## 接口与锁

依据 RED 的审查（`rk3588-gates/hsmfuzz/red/scope.md`，基线 ca9cc544），按修复后的代码更新。所有入口只有 root 能用（`/dev/acrn_hsm` 0600）。
`copy_*_user` 都是定长、拷一次，在拿锁之前（WAIT 在放锁之后拷出）；WAIT / COMPLETE 的 V10 变体按 `_IOC_SIZE` 拷 32 字节，不越界。

| 入口 | 锁 | 引用 / 资源 | 并发、另一个 fd、进程被杀 |
|---|---|---|---|
| VERSION / VM_QUERY / VM_RAM / IRQ_OWNER / GPA2HPA | 无 | 无 | 只读；GPA2HPA 把 HPA 交给用户（L6） |
| PAUSE / RESUME / CREATE / START | 无 | 无 | 任何 fd 对任何 vmid（DM 是 root，设计如此） |
| RESET / DESTROY | 消费者锁 → `mem_lock` →（DESTROY）`fd_lock` | DESTROY 释放 memseg 的 pin、模块页、该 VM 的 ioeventfd / irqfd | 消费者在跑时 EBUSY |
| IO_REQ_START / ATTACH | ATTACH：`hsm_attach_lock` → 消费者锁；START：消费者锁 | memremap io_req 页、kthread、`private_data` | 见“消费者归属” |
| IO_REQ_WAIT / COMPLETE / STOP | 消费者锁（STOP 在锁内 `kthread_stop`） | slot 的 `ready` / `in_dm` / `owner` | 见“消费者归属” |
| MEM_REGION | `mem_lock`，持锁等静默最多约 200 ms | 模块页 `mem_page` | 见 M2 |
| SET_MEMSEG / UNSET_MEMSEG | `mem_lock` → mmap_lock（pin） | 一次最多 pin 1 GB；每 VM 4 段 | 进程死后页仍被 pin，直到 UNSET 或 DESTROY（设计如此）；持锁 pin：L4 |
| SETUP_VM_EVENT_FD、IOEVENTFD / IRQFD | `event_lock`；`fd_lock`，IRQFD 挂 wqh | 持有 eventfd ctx 引用 | eventfd 关掉后 ctx 仍在，没有 UAF；DEASSIGN 核对注册者 |
| SET_IRQLINE / INJECT_MSI / PTDEV / ASSIGN | 无 | 无 | 直达 hypervisor；PTDEV / ASSIGN 能拿走 Service VM 的设备，不进 fuzz |
| MEM_CHECK / IO_PROBE（测试专用） | 无 | memremap / ioremap | 见 H1 |
| mmap / poll / trace | 无（mmap_lock 下） | peer RAM、trace 页 | mmap 只许 shared、不可执行，任何 fd 都能映射（ADR-0036） |
| release | `event_lock`、`fd_lock`，再逐个消费者锁 | 本 fd 的注册、它持有的 `in_dm` slot 退回 `ready`、`dm_file` 清空 | 进程被杀时的清理路径 |
| module exit | 逐个消费者锁，然后 `mem_lock` | 先 free_irq 再 cancel_work_sync；有欠账时保留 io_req 页 | fd 没关时不能卸载（fops 有 `.owner`） |

```mermaid
flowchart LR
  A[hsm_attach_lock] --> C["consumers[v].lock"]
  C --> M[mem_lock] --> F[fd_lock] --> W["eventfd wqh.lock（关中断）"]
  M --> MM["mmap_lock（pin）"]
  E[event_lock] --> W
  IO["hsm-io-req kthread"] --> F
```

## 发现

| # | 严重度 | 后果 | 原因 | 结论 |
|---|---|---|---|---|
| M1 | 中 | VM2 的 DM 收到 ENODEV，VM2 的 io_req 无人服务 | STOP 不查调用者：没 ATTACH 的 fd 找不到内核模式消费者，就退而停任意一个运行中的；ATTACH 过、自己 STOP 过的 fd 仍指着那个消费者，能停掉后来被 fd B 接管的它 | 已修（902d0d4e），见“消费者归属” |
| M2 | 中 | 之后每次 MAP 都 EBUSY；UNMAP 收不回；卸载报 `hsm: vm0 still exists; its page at 0x0 kept`，页永久泄漏 | MAP 先分配模块页并记进 `mem_page`，再等静默；等待失败直接返回，页和记录都留着 | 已修（96e5705f）：先等静默再分配，失败的 MAP 什么也不留 |
| H1 | 高 | 读整个 Service VM 的内核内存，绕过 STRICT_DEVMEM / lockdown；对有读副作用的 MMIO 或 Stage-2 没映射的地址，Service VM 收到外部中止 | 测试专用的 MEM_CHECK 对用户给的任意物理地址做 memremap 并读；IO_PROBE 在哪个 VM 里都读写探测地址 | 已修（96e5705f）：MEM_CHECK 只读 `HV_HSM_MEM_IPA` 那一页；Service VM 里两者都回 EPERM。模块在 init 时调一次只给 Service VM 的 `IRQ_OWNER` 判断自己是不是 Service VM |
| L1 | 低 | 请求丢失，直到该 fd 关闭；其间 STOP / RESET / DESTROY 都 EBUSY，VM2 的 vCPU 一直阻塞 | WAIT 认领 slot 之后才 `copy_to_user`，坏指针时 slot 留在 `in_dm` | 已修（902d0d4e）：拷出失败时 slot 退回 `ready`，除非同一 fd 的另一个线程已经 COMPLETE。同一 VM 内的 ABA 没有处理，见“已知缺口” |
| L2 | 低 | DM 死后卸载再加载，旧请求永远没人处理，vCPU 永久阻塞 | 卸载保留 io_req 页，slot 停在 PROCESSING 或 COMPLETE（DONE 没发出），新模块只扫 PENDING | 已修（902d0d4e）：新消费者把 PROCESSING 原子地改回 PENDING（走掉的 DM 已做的写会再做一次，与接管后相同），COMPLETE 的补发 DONE。另一处同源的问题不用重新加载也会出现：DONE 回 EBUSY 时一直重试，guest 自己的 reset 释放了 slot 之后就是永远；现在 slot 回到 FREE 或 PENDING（只有 hypervisor 释放 slot 才会这样）时丢弃 EBUSY 的 DONE，PROCESSING 时不丢 |
| L7 | 中（评审记为 Major，第二轮读代码发现） | arm64 上 io 线程可能丢掉一个还欠着的 DONE，vCPU 永远 BLOCKED_IO | L2 的丢弃修复引入：COMPLETE 先写 slot 状态、再写 `done_pending`，两者之间没有顺序；线程可能看见 `done_pending` 却读到旧的 PROCESSING，把它当成已释放 | 已修（902d0d4e）：`smp_store_release` / `smp_load_acquire` 配对；丢弃只在 FREE 或 PENDING 时，不在 PROCESSING。读代码发现，没有复现，没有测试走到 |
| L3 | 低 | 两个 consumer 的 `dm_file` 都是这个 fd，`private_data` 只指向其中一个 | 同一 fd 上两个 ATTACH（不同 VM）的“一个 fd 一个 VM”检查不在共同的锁下 | 已修（902d0d4e）：`hsm_attach_lock` 下检查并认领 |
| L4 | 低 | 用户缓冲由 userfaultfd 或 FUSE 支撑时，pin 无限期阻塞并持着 `mem_lock`；DESTROY 持消费者锁不可中断地等 `mem_lock`，release 又不可中断地等消费者锁，进程卡在 D 状态 | SET_MEMSEG 持 `mem_lock` pin，MEM_REGION 持锁 msleep | 未修，root 才能触发 |
| L5 | 低 | 768 MB 的 Service VM 上，一次 FOLL_WRITE pin 1 GB 未触碰的匿名映射就 OOM | ABI 允许一次 1 GB | 未修，设计如此；fuzzer 限在 4 页 |
| L6 | 低 | HPA 交给用户 | GPA2HPA 与 ACRN 相同 | 设计如此，root-only |

已核对、未发现问题：所有表的 vmid 上界（8）；eventfd 引用的加减；irqfd 在 eventfd 关闭后的处理；`hsm_exit` 先 free_irq 再 cancel_work_sync；trace mmap 的页引用；fops 的 `.owner`；V10 的拷贝长度。

### M1 的交错

```mermaid
sequenceDiagram
    participant A as fd A（VM2 的 DM）
    participant X as fd X（没有 ATTACH）
    participant H as hsm.ko
    A->>H: IO_REQ_ATTACH(2)：dm_file = A
    X->>H: IO_REQ_STOP
    Note over H: 修复前：hsm_pick 找不到内核模式消费者，退而选 VM2 的
    H->>H: kthread_stop，running = false
    A->>H: IO_REQ_WAIT
    H-->>A: ENODEV：VM2 的 io_req 无人服务
    Note over H: 修复后：VM2 的是 DM 模式，X 没有附着它 → EPERM
```

## 消费者归属

每个 VM 一个 io_req 消费者：内核模式（测试用的 `IO_REQ_START`）或 DM 模式（`IO_REQ_ATTACH`）。修复后谁能做什么：

| 操作 | 内核模式消费者 | DM 模式消费者 |
|---|---|---|
| ATTACH | 运行中：EBUSY | 没在运行：任何 fd 起一个，`dm_file` = 它。运行中且已脱离（DM 死了，`dm_file` 为空）：任何 fd 接管。运行中且有 DM：EBUSY。一个 fd 同时只附着一个 VM，在 `hsm_attach_lock` 下检查并认领 |
| WAIT | EINVAL | 只有 `dm_file` 那个 fd；别的 fd EPERM |
| COMPLETE | — | 只有取走这个 slot 的 fd（`owner[slot]`）；别的 fd EPERM |
| STOP | 任何 fd；没附着过的 fd 停编号最小的运行中的那个 | 只有附着过它的 fd（`private_data` 指着它），而且它仍是 `dm_file` 或已脱离；别的 fd EPERM |

已脱离的 DM 消费者，实际上由新 DM 先 ATTACH 接管，再回答欠着的请求并 STOP（`hyper-dm --reclaim` 就是这样做的）。
测试工具 `hsm_test` 从没附着过的 fd 直接 STOP 一个 DM 消费者的捷径没有了。

## MEM_REGION 与 CREATED 的 VM

HSM 的 MEM_REGION ioctl（测试用的单页映射）以前对任何目标都先等“已暂停且静默”。CREATED 的 VM 从不运行、不会暂停，于是等满约 200 ms 后回 EBUSY，在 M2 之下还留下了页。
修复后只对 STARTED 的目标等静默，其余直接交给 hypervisor 判断：CREATED 的照原样改（ADR-0038），EMPTY 的回 EINVAL。

## fuzzer

`tests/guest/hsm_fuzz/hsm_fuzz.c`：静态 aarch64 二进制，由 `make hsm` 构建。
- 按种子：3 个进程 × 4 个线程，共享一张 fd 表（HSM fd 与 eventfd 混在一起）；随机执行 31 种操作：各 ioctl（参数“一半像样”）、open / close / dup、mmap（peer RAM 与 trace）、poll、fork 后 SIGKILL 子进程。
- 父进程随机 SIGKILL worker 再重启；ticker 线程每 5 ms 发 SIGUSR1，打断阻塞中的 WAIT。
- 定向用例：`stop-other`、`stop-stale`（M1）、`map-leak`（M2）、`test-only`（H1）、`wait-fault`（L1）。
- **刻意排除**，因为用合法手段就能打挂 Service VM 或静态 VM：
  - VM_START；
  - 对 VM0 / VM1 的生命周期、MEM_REGION、SET_MEMSEG、IRQ、MSI、ioeventfd、io_req 调用；
  - SET / RESET_PTDEV_INTR、ASSIGN / DEASSIGN_DEVICE（会拿走 Service VM 自己的设备）；
  - 写 peer RAM；
  - 超过 4 页的 SET_MEMSEG（一次 pin 1 GB 就是 OOM，L5）。
- MEM_CHECK 与 IO_PROBE 现在在内：Service VM 拒绝它们。

`tests/integration/run_hsm_fuzz.py`（`make test-hsm-fuzz`）用与门禁相同的 hypervisor 和 QEMU 参数，在 VM0 里跑 fuzzer，然后检查：
- VM 都回到 EMPTY；`nr_foll_pin_acquired - released` 回到基线；
- dmesg 没有 BUG / WARNING / KASAN / lockdep / 睡眠告警 / `hsm: … kept`；kmemleak（内核有就查）没有新泄漏；
- 定向用例通过；rmmod 成功且没有 kept 告警；重新加载后 hyper-dm 能拉起 VM2；
- 整轮的内核记录从 `/dev/kmsg` 流式读出，前后各写一个标记；记录序号有缺口或缺标记就算失败（“every kernel record of the run read”）；读者在 debug 内核上排空得慢，结束前最多等 30 s 看到结束标记；
- 随机运行之前还查一次 L2：DM 被杀时持有的请求，在卸载、重新加载 hsm.ko 之后由新 DM 服务。

2026-12-28 补：随机运行之前还有两组用真实 DM 的定向用例：`vm_event_cases`（2026-12-26）和 `foreign_cases`。后者让别的进程在 DM 装载或运行 VM2 时换掉、启动、复位或暂停它，共 34 项检查，每次多 20 s，见 [DM 运行期间，VM 被别的进程改了状态](2026-12-28-dm-foreign-lifecycle.md)。pin 页数现在先读 `/proc/sys/vm/stat_refresh` 再算，不再受按 CPU 计数的滞后影响。

`linux-gate-images` 拆出 `linux-gate-build`（hypervisor 构建与 USB 盘），`test-hsm-fuzz` 复用它而不校验固定镜像；`test-linux` 的行为不变。

## debug 内核

- 配置：门禁 .config 加 `DEBUG_KERNEL`、`KASAN`（generic、outline）、`PROVE_LOCKING`、`DEBUG_ATOMIC_SLEEP`、`DEBUG_KMEMLEAK`、`DEBUG_LIST`，`PANIC_ON_OOPS=n`。
- 配方：`hv-artifacts/hsmfuzz-kernel/{build.sh,initramfs.sh,debug.config}`（副本在 `rk3588-gates/hsmfuzz/red/`）。在 D 上 nice 19 构建；initramfs 是门禁那份后面再接一个 cpio，装重编的模块、hsm.ko 和 `/hsm_fuzz`。
- 运行：`make test-hsm-fuzz LINUX_IMAGE=<debug Image> LINUX_INITRD=<debug initramfs> HSM_FUZZ_SEED=1 HSM_FUZZ_SECONDS=120`。不进门禁：TCG 下很慢，镜像也不固定。

| 运行 | 代码 | 结果 |
|---|---|---|
| RED seed 1，120 s | 修复前 | 约 2.4 万次调用；KASAN / lockdep / kmemleak 无报告（启动日志确认三者都已初始化；“无报告”只覆盖环形缓冲里剩下的部分，见下）；M1、M2 那 5 个 FAIL |
| RED seed 2，600 s | 修复前 | 约 12.3 万次调用；无报告；同样 5 个 FAIL |
| GREEN seed 1，120 s（`final2-debug-seed1.log`） | 评审前 | 28294 次调用；全部检查通过，包括重新加载与 `wait-fault` |
| GREEN seed 2，300 s（`final-debug-seed2.log`） | 评审前 | 72047 次调用；全部检查通过 |
| 第一轮评审后 seed 2，300 s（`f3-debug-seed2.log`） | 第一轮评审后 | 70927 次调用；`kmsg: 345 records 0 gaps`，两个标记都在；全部检查通过，包括重新加载 |
| 最终 seed 2，60 s（`f4-debug-seed2.log`） | 最终 | 15354 次调用；`kmsg: 198 records 0 gaps`；全部检查通过，包括重新加载 |

**WAIT 和 COMPLETE 几乎没被随机覆盖**：没有运行中的 VM2 发 io_req，随机运行里它们成功 0 次（每次运行都是）。它们只由 `wait-fault` 用例和重新加载那一步走到。

## 结果

提交（在 99950ea8 上，评审后）：
- `902d0d4e [guest][fix] hsm: keep each io_req consumer and request with its fd`
- `96e5705f [guest][fix] hsm: free a failed map and refuse test reads elsewhere`
- `dfc570d8 [tests][test] hsm: fuzz the ioctl interface from the Service VM`

评审前的版本是 c21b7516、792145d0、e62b305f，第一轮评审后是 d1b7e6f9、0a7a5ff2、9ef25b31。下面的 `final*` 日志跑在评审前的版本上，`f3-*` 跑在第一轮评审后的版本上，`f4-*` 跑在最终版本上。

GREEN 在 D 上的运行（`rk3588-gates/hsmfuzz/green/`）：
- 门禁内核，`test-hsm-fuzz`，评审前：seed 1 60 s（约 139 万次调用）、seed 2 300 s（约 690 万次调用），全部检查通过。
- 第一轮评审后（`f3-cand-seed2.log`）：seed 2 300 s，约 679 万次调用，`kmsg: 12308 records 0 gaps`，两个标记都在，全部检查通过。
- 最终（`f4-cand-seed2.log`）：seed 2 60 s，约 136 万次调用，`kmsg: 2516 records 0 gaps`，重新加载与全部检查通过。
- **关于“dmesg 干净”**：一轮 300 s 打出 12308 条内核记录（每释放一个 irqfd / ioeventfd 一行），门禁内核的环形缓冲是 128 KB（`LOG_BUF_SHIFT=17`），评审估计约能放 4096 条（未实测）。所以 RED 的运行和 GREEN 评审前的运行（`final*`）里的“dmesg 无报告”只覆盖了一轮的末尾，前面的记录已被覆盖。评审后改成流式读 `/dev/kmsg`，才覆盖整轮。
- `make host-test`：第一轮评审后的三个提交上各一次，每次 101 行 PASS、0 个 FAIL（`ht-d1b7e6f9.txt`、`ht-0a7a5ff2.txt`、`ht-9ef25b31.txt`）。最终版本由门禁补跑，见下。
- 第一遍（`final-test-linux.log`、`final-debug-seed1.log`）各有一处失败，都出在门禁脚本自己的检查（“panic in log”、“pinned pages … FAIL: 0 more”）；按 `runs2.sh` 的说明修了脚本里回显的正则之后，第二遍通过。这一条的原因是按脚本注释推断的。
- 变异（评审前的代码；`mut.log`、`mut2.log`，改动见 `mut.diff`）：去掉新消费者的 PROCESSING → PENDING、STOP 的归属检查、WAIT 失败时的退回，以及把 MAP 改回“先记页再等静默”。两次变异构建里，`stop-other`、`stop-stale`、重新加载、`wait-fault`、`map-leak` 和卸载检查都转成 FAIL。哪一处改动进了哪一次构建，日志里没写。

### 门禁轮

`make test-linux` 在最后一个 `hsm_test` 检查之后跑一轮 30 s、seed 1 的 fuzz：随机运行、泄漏 / kmsg 流 / dmesg / 卸载检查和定向用例。它还在 VM1 里跑 `test-only` 用例，在 VM1 探测时跑 `wait-fault`。
两份门禁 initramfs 都换成新模块，arm64 那份还带 fuzzer：arm64 `913072b4`，x86 `a6224a28`；Image `b18aec3a`、bzImage `e3b64320` 不变。hsm.ko arm64 `a63f283f`、x86 `59f4edba`，`hsm_fuzz` `fda858e7`。（第一轮评审后是 arm64 `4db2cc0a`、x86 `3f811bcd`，hsm.ko `8672a143` / `7276e8ca`；评审前是 `918495c1` / `bada89b2`，hsm.ko `e9fbabe2` / `89e72258`；`green/SHA256SUMS` 还是评审前那一版的。）

GREEN 的预跑：`make test-linux` 通过（`final2-test-linux.log`，这一轮约 56 万次调用），`make test-x86-linux` 通过（SVM，`final2-x86-linux.log`）。第一轮评审后：`f3-test-linux.log` 通过（约 56 万次调用，`kmsg: 1363 records 0 gaps`，`Linux XVM PASS`），`f3-x86-linux.log` 通过（`x86 Linux PASS (SVM)`）。最终：`f4-test-linux.log` 通过（约 57 万次调用，`kmsg: 1346 records 0 gaps`，`Linux XVM PASS`）；最终版本没有 x86 的预跑日志。

### 门禁、上板与评审

- D，在 dfc570d8 和候选镜像上：`make test`、`make test-linux` ×2、`make test-hsm-fuzz`（种子 3，300 s）、`make test-x86`、x86 DM 门禁（SVM、VMX 各一次）、30 分钟 soak、`dm_tee` 全部通过；每个提交的 host-test 都是 101 PASS。
  - x86 Linux 门禁：VMX 通过；SVM 三次里失败一次。失败那次 VM2 的一条命令回显完整，提示符也回来了，只少了中间一行 `GATE_167_END:0`（连同 CR LF 正好 16 字节）。
  - VM2 的 shell 走 hypervisor 的虚拟串口，不经过 `hsm.ko`，判断与本片无关；丢失原因未知，单独排查。旧镜像三次都通过，次数太少，不能当作对照结论。
- RK3588（2 次上电）：Linux 回归通过，新 `hsm.ko` 能加载；DM 被杀后的 `--reclaim`、VM2 重启三次、VM1 重启都正常。
  - 第一次上电时驱动脚本出错，fuzzer 跑在了 VM1 里：`IO_PROBE` 读的地址在板上没有设备，VM1 内核报了 959 次 Oops，VM1 继续运行（缺口 10）。
  - 第二次在 VM0 里跑 30 s，内核日志干净。但当时 VM2 正由另一个 DM 运行，之后新启动的 DM 没有退出，VM2 停在 paused（缺口 11）。
  - 没有做的：从空的 VM2 开始 fuzz，再正常启动 VM2。这个顺序只在 QEMU 上验证过。
- 独立评审：第一轮两个 Minor；第二轮又看了一次，发现 L7（Major）。都已修复，最后一次改动由架构师核对。

## 已知缺口

1. **L2 的两处新修复和 L7 都没有测试覆盖**：COMPLETE 的 slot 在新消费者启动时补发 DONE；slot 已释放时丢弃 EBUSY 的 DONE，以及丢弃前的 release / acquire 顺序。没有测试和变异走到这些路径，只靠读代码；L7 也没有复现过。另外（读代码推断），卸载时 VM 还在，memseg 的 pin 仍保留，新模块不认识它们，直到 Service VM 重启（ADR-0038：宁可泄漏）。
2. **L1 在同一 VM 内的 ABA**（读代码推断）：WAIT 拷出失败、重新拿锁之前，同一 fd 的另一个线程 COMPLETE 了这个 slot，vCPU 又在同一 slot 发了新请求，又被同一 fd 的 WAIT 取走；这时 `owner` 与 `in_dm` 的检查都通过，失败的 WAIT 会把别人手里的请求退回 `ready`，同一个请求被交出两次。只有同一 fd 的多个线程乱用 slot 才会出现。
3. **L4**：持 `mem_lock` 时 pin 与 msleep，userfaultfd / FUSE 缓冲能让进程卡在 D 状态。
4. **L5**：SET_MEMSEG 一次最多 pin 1 GB，小内存的 Service VM 会 OOM。
5. **L6**：GPA2HPA 把 HPA 交给用户。
6. **x86 没有 fuzz**：fuzzer 只用 uapi、与架构无关，但 run 脚本和 debug 内核是 arm64 的；x86 门禁只换了模块。
7. WAIT / COMPLETE 只由定向用例覆盖，随机运行里成功 0 次；需要一个持续发 io_req 的 VM2 才能随机化。
8. `STOP` 不带 vmid：没附着过的 fd 停的是编号最小的内核模式消费者（代码里的 `shortcut:`）。
9. **对 Service VM 的 root 仍开着的测试入口**：内核模式的 `IO_REQ_START`，以及 MEM_REGION 的单页映射（模块的 scratch 页，能映射进任一 VM，包括静态 VM）。它们不属于 ABI 契约（ADR-0035），但 Service VM 里的 root 能用；这一片没有关。
10. **`IO_PROBE` 在静态 VM 里仍可用**：地址上没有设备时，该 VM 的内核会报 Oops。只伤那个 VM 自己，而且要 root 才能调用。
11. ~~**运行中的 VM2 被别的进程销毁后，新 DM 收不到关机事件**~~（2026-12-26 补：已修，DESTROY 结束该 vmid 的注册并通知旧 DM，见 [VM 被别的进程销毁之后](2026-12-26-vm-event-after-destroy.md)）：旧 DM 还占着该 vmid 的电源事件注册，新 DM 注册得到 EBUSY，关机后不退出，内存页也不释放。QEMU 上能复现，旧 `hsm.ko` 也一样，不是本片引入。
