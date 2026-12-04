# HSM-011：Service VM 的 trace / log 模块与收集器

**状态**：实现完成，gate 全部通过（见“结果”），待关卡②（架构师）。
**Linear**：H-191（HSM-011）。
**架构覆盖**：通用。内核部分在 `hsm.ko` 里，arm64 与 x86 都编过（x86 只编模块、不跑）；收集器是用户态程序，
`make hyper-trace`（arm64）与 `make hyper-trace-x86` 都编，`make host-test` 每次用 host 编译器编一遍 x86 版。
arm64 的 Linux gate 跑全链路；x86 的 Linux gate 不接（见“不做”）。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。
**风险**：R1（guest 内核模块与用户态工具；不改 hypervisor 代码，只改 `arch/arm64/include/arch/hypercall.h` 里一行注释的文件名）。

## 现状（`git grep` 核实）

- **hypervisor 侧已就绪**（HV-032，`hypervisor/debug/sbuf.c`）：`HC_SETUP_SBUF`（`0x0302`，ABI 1.5，只限 Service VM，只在 debug 构建分发，
  release 回 `HC_ENOSYS`）。a1 = pCPU（`>= NR_CPUS` 回 EINVAL），a2 = 0 trace / 1 log，a3 = 页对齐 GPA（0 = 注销）；值字是被替换那次登记的
  统计（`[31:0]` 丢弃数，bit 32 `HC_SBUF_STOPPED`）。登记时检查 magic、`ele_size`（32 / 80）、`ele_num >= 2`、`size == ele_num * ele_size`、
  头加环不超过 128 KB、head/tail 合法、整块在调用者 RAM 里且 host PA 连续。满了而且没设 `OVERWRITE_EN` 就丢新条目，只计入 hypervisor 自己的丢弃数。
- **HSM 不认识这个调用**：`guest/hsm/hsm_hc.h` 没有 `0x0302`，`HV_HSM_ABI_MINOR` 是 3，HSM 向用户态报告 min(hypervisor, 3) = 1.3。
  两个 Linux gate 断言 `version 1.3`、DM 的 `ABI 1.3`。HV-032 spec 的“不做”写了触发条件：做 HSM-011 时加号、升 minor 到 5、卸载前注销。
- **模块是单文件**：`guest/hsm/Makefile` 只有 `obj-m := hsm.o`，源文件就是 `hsm.c`；`tests/x86/linux/build.sh` 和 devlog 的配方按文件名拷贝。
  hypercall 封装 `hsm_hvc5`、`hsm_errno` 是 `hsm.c` 里的 static 函数。
- **ACRN 参照**：内核 `acrn_trace.c`（每 pCPU 一个 `/dev/acrn_trace_<n>`，可 mmap）、`acrn_hvlog.c`（`/dev/acrn_hvlog_cur_<n>`，read）；
  用户态 `misc/debug_tools/acrn_trace/acrntrace.c`（每个设备一个读线程，写 `<dir>/<n>` 二进制文件）、`sbuf.c` 的 `sbuf_get`（不检查 head/tail）、
  `scripts/acrntrace_format.py`（32 字节记录：tsc、`event:48|n_data:8|cpu:8`、两个 u64）、`acrn_log/acrnlog.c`（按 `"][seq="` 认消息头）。
- **Service VM 的 pCPU 数**：gate 里 VM0 有 2 个 vCPU，但 hypervisor 有 4 个 pCPU（`board.mk`），VM2 的退出在 pCPU 2–3 上。
  `num_possible_cpus()` 不是 pCPU 数，只能问 hypervisor。
- **busybox**：VM0 没有 python，只有 `od`、`tail`、`wc`、`killall`；gate 要把记录搬回 host 才能用格式化脚本检查。

## 决定

### 内核部分放进 `hsm.ko`，新文件 `hsm_trace.c`

- 按架构师的决定，不另起模块。Kbuild 的复合模块不能有一个与模块同名的源文件，所以 **`hsm.c` 改名为 `hsm_main.c`**，
  `Makefile` 写 `hsm-y := hsm_main.o hsm_trace.o`；模块名、`/hsm.ko`、`/proc/modules` 里的 `hsm` 都不变。
  `hsm_hvc5`、`hsm_errno` 去掉 static，与 `hsm_trace_init/exit` 一起在 `hsm_hc.h`（模块内部头）声明。
- 跟着改的地方：`tests/x86/linux/build.sh` 的拷贝清单、`arch/arm64/include/arch/hypercall.h` 一处注释、devlog 配方。
  旧的 devlog 配方里写的 `hsm.c` 是历史，不改。

### 分配与登记（加载时，每 pCPU、每类型一个）

- 每个缓冲区 `alloc_pages_exact(128 KB, GFP_KERNEL | __GFP_ZERO)`：页对齐、物理连续，正好是 hypervisor 的上限。
  头按 hypervisor 的检查写：magic、`ele_size`（trace 32、log 80）、`ele_num = (128 KB − 64) / ele_size`（4094 / 1637）、`size = ele_num × ele_size`，
  head = tail = 0，**flags = 0（丢弃模式）**。GPA = `virt_to_phys`（Service VM 的物理地址就是它的 GPA）。
- **pCPU 数靠探测**：pCPU 0、1、… 依次登记 trace 再登记 log，直到某个 pCPU 的 trace 回 EINVAL（越过 hypervisor 的最后一个 pCPU）。
  上限 64 只是防跑飞。gate 上得到 4。
- **回什么就怎么办**（`hsm_errno` 之后）：
  - pCPU 0 的第一次就是 `-ENOSYS`（release hypervisor）或 `-EPERM`（不是 Service VM）：打一行 `hsm: no hypervisor trace/log buffers (<rc>)`，
    不建设备，**模块照常加载**；
  - pCPU n>0 的 trace 回 `-EINVAL`：正常结束；
  - 其他失败：`pr_warn` 一行，保留已经登记的，模块照常加载。
  - 成功时打 `hsm: trace/log buffers on <n> pCPUs`。值字不为 0 说明替换了一次遗留的登记（上一个模块没注销），打一行带丢弃数。
- 每个缓冲区一个 misc 设备：`/dev/acrn_trace_<pCPU>`、`/dev/acrn_hvlog_<pCPU>`（ACRN 的名字；log 不分 cur/last），0600。
  **只提供 mmap**（offset 0，长度 ≤ 128 KB，必须 `MAP_SHARED`、不可执行），页用 `vm_insert_page` 插入，映射持有页引用。
  一个设备同时只允许一个打开者（`-EBUSY`）：head 归唯一的读者。
- **卸载**：先 `misc_deregister`，再用 GPA 0 注销，注销成功才 `free_pages_exact`，并打 `hsm: pCPU<n> <type> unregistered, <k> dropped[, stopped: corrupt head/tail]`。
  注销失败就不释放（hypervisor 还会写），打警告，泄漏这 128 KB。还开着的映射靠页引用活到 munmap，不会指向别人的页。
- **关机 / 重启 / kexec**：`register_reboot_notifier`，在回调里注销全部登记（不释放内存）。卸载时再注销一次是无害的（空槽注销回 OK）。

### ABI：HSM 的 minor 升到 5（ADR-0035 规则 1）

- `HV_HSM_ABI_MINOR` 3 → 5。1.4（`HC_VM_IRQ_THROTTLE`）没有 HSM 面向用户态的东西，1.5 的用户态接口就是上面两类设备和 `hsm_uapi.h` 里的布局，
  所以 HSM 现在支持到 1.5 为止的全部用户态接口。报告规则不变：min(hypervisor minor, 5)。
- 对着 1.3 / 1.4 的 hypervisor：报告 1.3 / 1.4，`0x0302` 回 ENOSYS，没有设备，与 release 一样处理。
- 对着 release hypervisor：版本照样是 1.5（版本不分构建），但没有设备。**用户态判断“有没有 trace”看设备是否存在，不看 minor**，
  与 ADR-0035 HV-032 修订里“按 ENOSYS 判断”一致。
- arm64 Linux gate 的期望从 1.3 改到 1.5（`version 1.5`、`dm: vm1 attached, ABI 1.5`，共 7 处）。x86 的两个 gate 不改：钉住的 x86 镜像里还是旧
  `hsm.ko`，报告 1.3。触发条件：x86 镜像按新 `build.sh` 重建时，`run_x86_linux_test.py` 的期望一起改成 1.5。

### 用户态布局放进 `hsm_uapi.h`

`struct hv_hsm_sbuf`（64 字节头，字段与 `hypervisor/include/sbuf.h` 一一对应）、`struct hv_hsm_trace_entry`（32 字节）、magic、两个 flag、
两种条目大小、128 KB 上限。它是 mmap 出来的那块内存的用户态契约，模块和收集器都 include 它（双许可，ADR-0031）。
hypervisor 的 `sbuf.h` 用自己的 `<types.h>`（`u64` 是 `unsigned long`，与内核的 `unsigned long long` 冲突），guest 侧不能直接 include；
两边各自用 `_Static_assert` 固定 64 / 32 字节，和 io_req 页的做法一样（`hsm_main.c` 抄 `io_req.h` 的偏移）。

### 收集器 `hyper-trace`（`misc/debug_tools/hyper_trace/`，BSD-3-Clause）

- 用法 `hyper-trace SECONDS DIR DEVICE...`：**每个设备 fork 一个读者进程**（每 pCPU、每类型一个），各自 mmap、把条目写到
  `DIR/<设备名>`：trace 写 ACRN acrntrace 的 32 字节二进制记录，log 写文本，一条消息一行。SECONDS 到了（0 表示直到 SIGTERM / SIGINT）
  再取一次就退出，在 stderr 报 `hyper-trace: <dev>: <n> entries, found full <k> times`。退出码取最差的读者。
- **环的读取**（`sbuf_reader.c`，host 测试的对象）：
  - 打开时对头做一次快照检查：magic、条目大小是 32 或 80、`ele_num >= 2`、`size == ele_num × ele_size`（64 位算）、头加环不超过映射长度；
    之后只用快照里的 `ele_size`、`size`。
  - 每次取：head（自己的）和 tail（acquire）各读一次，**都要小于 size 且是 `ele_size` 的整数倍**，否则返回 −1，什么都不读不写；
    读者打 `corrupt ring (head .. tail .. size ..), stopped`，以状态 2 退出。不会悄悄信任损坏的环。
  - head == tail 为空；否则拷出条目，release 之后写 head。
- **溢出：跟随登记时的 flags，只支持丢弃模式**。HSM 不设 flag，满了由 hypervisor 丢新条目并计数（卸载时 dmesg 里的 `dropped`）。
  读者能看到的只有“取的时候环是满的”，计入 `found full`，作为“这期间可能丢过”的信号。
  **覆盖模式拒绝打开**：覆盖时 hypervisor 会在读者拷贝的同时改写那个槽并推进 head，读者拿到的条目可能是半新半旧的，
  消费端没有任何办法发现（生产者没有序号或 seqlock）。所以不是“支持得不好”，而是不能正确支持。
- log 文本：条目是 80 字节，消息的最后一个条目含 NUL。读者每个条目写到 NUL 为止，有 NUL 就换行。
  hypervisor 在环满时停在第一个失败的条目，消息的后半截会和下一条接在一行里（与 ACRN 一样）。
- **格式化脚本** `trace_format.py`：按 ACRN acrntrace_format 的记录格式解析，打印 `CPU<n> <tsc> <事件>`；同时检查：记录完整、
  事件是本 hypervisor 发的三种 `TRACE_2L`（`0x10` 退出、`0x10001` 外部中断、`0x10012` hypercall）且载荷两个字、`cpu` 是文件名里的 pCPU、tsc 不倒退。
  不合格就以非零退出。gate 的 host 侧 import 同一个 `parse()`。

```mermaid
sequenceDiagram
    participant C as hyper-trace（每设备一个读者）
    participant M as hsm.ko（hsm_trace.c）
    participant H as hypervisor（debug/sbuf.c）
    participant P as 各 pCPU 的热路径
    M->>M: 每 pCPU、每类型 alloc_pages_exact(128 KB)，写头（flags 0）
    M->>H: HC_SETUP_SBUF(pCPU, id, GPA)
    H-->>M: OK（值字 = 旧登记统计） / EINVAL（pCPU 越界：探测结束） / ENOSYS（release） / EPERM
    M->>M: misc_register /dev/acrn_trace_n、acrn_hvlog_n
    loop 每个事件
        P->>H: trace_2l / printk
        H->>H: 校验 head/tail，写条目 → release → tail；满了丢弃并计数
    end
    C->>M: open（独占）+ mmap（MAP_SHARED，插入页）
    C->>C: 快照检查头（magic、条目大小、size、映射长度、非覆盖）
    loop 每 10 ms
        C->>C: 读 head、tail（acquire）并校验；拷条目；release 写 head
        C->>C: 写 DIR/acrn_trace_n（二进制）或 acrn_hvlog_n（文本）
    end
    M->>H: 卸载 / 关机：HC_SETUP_SBUF(pCPU, id, 0)
    H-->>M: 丢弃数 | STOPPED
    M->>M: 注销成功才 free_pages_exact
```

### GoF 对照

- **Proxy（保护代理）**：misc 设备把一块内核页以 mmap 的形式交给用户态，只允许共享、不可执行、长度受限、一个打开者，
  用 Linux 已有的 `file_operations` 表达，没有新的间接层。
- **Template Method / Strategy（按类型的读者）**：放弃。trace 和 log 只差“写二进制”还是“写到 NUL 加换行”，读者里一个三元表达式就够。
- **Observer（hypervisor 推送 / 读者订阅）**：放弃。生产者是 hypervisor，没有通知机制；读者每 10 ms 轮询，与 ACRN acrntrace 相同。
  需要更低延迟时再加 upcall（见“不做”）。
- **Producer–Consumer 环**不是 GoF 模式，照 ACRN 的布局与所有权（读者只写 head）。

## 不做

- **x86 的 Linux gate 接线**（AMD 后续票）：`build.sh` 已拷新文件、编收集器进 `/bin/hyper-trace`，但没有重建、也没重钉 x86 镜像，
  `run_x86_linux_test.py` 不改。触发条件：重建 x86 镜像时，版本期望改 1.5，并照 arm64 加 trace / log 检查。
- **覆盖模式**：见上，消费端做不对。触发条件：确实需要“保留最新”时，先给 hypervisor 的条目加序号（或 seqlock），再在读者里校验。
- **读者唤醒（upcall / poll）**：轮询 10 ms。`shortcut:` 触发条件：trace 量大到 10 ms 内能填满 4093 条（`found full` 经常不为 0）时，
  加 poll 或缩短间隔，或者加大缓冲区（hypervisor 侧也要放开 128 KB）。
- **read() 接口、ACRN 的 `acrn_hvlog_last_<n>`（上次启动的日志）**：Service VM 不能重启（HV-032 不做），没有“上次”。
- **运行时按级别收集**：hypervisor 的 `LOG_MEM_LEVEL` 是编译期常量（HV-032 的 `shortcut:`）。
- **收集器按 seq 跨 pCPU 合并日志**（ACRN acrnlog 做的事）：每个 pCPU 一个文件，各自有序；需要全局顺序时按 `seq=` 排序即可。

## 验证

- **host-test `hyper_trace_test`**（编译真实的 `sbuf_reader.c`，测试自己按 hypervisor 的丢弃模式写环）：
  - 打开：合格的 trace / log 头接受；`OVERRUN_CNT_EN` 单独接受；`OVERWRITE_EN`、坏 magic、条目大小 48、`ele_num` 1、size 不等、超出映射 1 字节、
    `ele_num × ele_size` 在 32 位回绕都拒绝；
  - 顺序与回绕：空环不动输出；10 条分 5 轮，head 回绕两次，内容按序；
  - 满：生产者丢第 4 条；读者在两次满时各计一次，按序取完 5 条；
  - 损坏：7 组 head/tail（越界、未对齐、接近 2³²）都返回 −1，整块内存一字节不变，输出不动；打开后头里的 size 被改大，仍按快照拒绝。
- **`make host-test` 顺带 `make hyper-trace-x86`**（host 编译器，静态）：x86 版收集器每次都编。
- **gate self-test**（`run_linux_xvm_test.py --self-test`）：`trace_format.parse` 接受三种事件；拒绝不完整记录、tsc 倒退、未知事件、载荷 4 个字、
  别的 pCPU 的记录；`od` 输出夹着 `[hv]` 行也能还原字节。
- **`make test-linux`**（新 initramfs）：
  - VM0 的 dmesg 有 `hsm: trace/log buffers on 4 pCPUs`，`/dev` 下正好 `acrn_hvlog_0..3`、`acrn_trace_0..3`；
    VM1 打 `hsm: no hypervisor trace/log buffers (-1)`，没有设备；
  - VM2 停在 shell 时（pCPU 2–3 在 VM2 运行之前没有任何事件），VM0 跑 `hyper-trace 2 /tmp/trace /dev/acrn_trace_*`：4 个读者都报条目数 > 0；
    每个文件的前 64 条和后 64 条经 `trace_format.parse` 检查（事件、pCPU、tsc 不倒退，文件长度是 32 的倍数，前段最后一条不晚于后段第一条），
    hypercall 记录的 vmid < 3、中断记录的 INTID < 1020；合起来正好是退出、外部中断、hypercall 三种；
  - VM2 运行期间后台跑 log 读者；VM2 关机后 SIGTERM，4 个读者都报告并退出；log 里有
    `[<us>us][cpu=<n>][sev=5][seq=<n>]:[hv] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs`；
  - 最后 `rmmod hsm`：8 个缓冲区都 `unregistered`，没有 `stopped`、`failed`、`replaced`，`/dev` 下没有 `acrn_*`；
    再 `insmod`：第二次 `trace/log buffers on 4 pCPUs`，没有 `replaced`，收集器 1 秒读到 pCPU0 的条目。
- **release 冒烟**：`qemu_virt_release_defconfig` 的 hypervisor 起两个 Linux，VM0 的模块照常加载，dmesg 有 `hsm: no hypervisor trace/log buffers (-38)`（`-ENOSYS`），
  没有 `acrn_trace_*` / `acrn_hvlog_*`，输出里 0 行 `[hv]`。
- **`make test`**：回归（4 项静态检查 + 39 个 QEMU 场景）。
- **x86 编译**：`hsm.ko` 对钉住的 x86 内核树（`x86-linux-gate/linux-build`）`W=1` 编译 0 警告；`make hyper-trace-x86` 用 `x86_64-linux-gnu-gcc` 编过。
- **变异**：每个新检查一次，跑完恢复。

## 结果

2026-12-03，工具链 arm-gnu 13.3.rel1；模块对 `../linux-6.12.103-rng` 编译（vermagic `6.12.103-hv+ SMP mod_unload aarch64`）。

| gate | 结果 |
|---|---|
| `make host-test` | rc=0；`hyper_trace PASS (73 assertions)`，x86 收集器（host `cc -static`）编过 |
| `make test` | rc=0，`ALL PASS`；4 项静态检查 + 39 个 QEMU 场景。日志里唯一的 FAIL 行是 pause-fault 有意的负向 oracle |
| `make test-linux` | rc=0，`Linux XVM PASS`，initramfs `build/gate/initramfs.cpio.gz`（`3380f217…`，第 2 行已更新），Image `bd67015b…` 不变 |
| release 冒烟 | `build/rel-linux`（`qemu_virt_release_defconfig`、`HV_GUEST=linux`）rc=0，`nm` 里没有 `sbuf_setup`、`trace_2l`；同一 initramfs 启动到 `vm0:~ #`，VM0 打 `hsm: no hypervisor trace/log buffers (-38)`、没有 `load failed`，输出里 0 行 `[hv]`。release 没有控制台输入，所以只读启动输出 |
| x86 编译 | `hsm.ko` 对 `x86-linux-gate/linux-build` `W=1` 0 警告；`make hyper-trace-x86`（`x86_64-linux-gnu-gcc`）rc=0 |

`make test-linux` 的 HSM-011 证据行：

```
HSM-011: trace pCPU0 47738, pCPU1 47027, pCPU2 4284, pCPU3 4283 entries in 2 s; first/last 64 per pCPU well-formed, monotonic
HSM-011: log [56947820us][cpu=2][sev=5][seq=279]:[hv] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs
HSM-011: unload unregistered pCPU0 hvlog 0 dropped, pCPU0 trace 1454646 dropped, pCPU1 hvlog 0 dropped, pCPU1 trace 1527547 dropped, pCPU2 hvlog 0 dropped, pCPU2 trace 72019 dropped, pCPU3 hvlog 0 dropped, pCPU3 trace 35177 dropped; reload registered again, collector read pCPU0
```

trace 的丢弃数很大，这是预期：gate 只在 2 秒里读 trace，其余时间环是满的，丢弃模式下新条目全部丢掉。log 一条都没丢。

**gate 调试中发现的两点**（都改在 gate 里，不是产品缺陷）：pCPU 2–3 在 VM2 运行前没有任何事件（没有 vCPU 就没有 tick 退出），
所以 trace 检查挪到 VM2 停在 shell 时；“前 64 条里有 HSM 的登记调用”第一次碰巧成立、第二次不成立（登记之间夹着 misc 设备创建引起的退出），
改为检查三种事件都出现、载荷在合理范围。

**变异**（每次一处，跑完恢复）：

- host，`sbuf_reader.c` 17 个，全部被杀：magic、条目大小、`ele_num >= 2`、64 位乘法、映射长度、覆盖模式拒绝、head 越界、tail 越界、
  head 对齐、tail 对齐、满计数、回绕、按头里的 size 校验 head（最初存活，补了“只有 head 越界”的用例后被杀）、按头里的 size 校验 tail、
  空环判断、`taken` 计数、满判断取反；
- gate self-test，`trace_format.py` 6 个 + `hex_records` 1 个，全部被杀：不完整记录、载荷字数、未知事件、pCPU、tsc 倒退（两种写法）、不过滤 `[hv]` 行；
- QEMU 1 个：模块登记时设 `OVERWRITE_EN`，`make test-linux` rc=2，4 个读者都报 `not a trace or log buffer`。

**flake**：没有遇到。

**时间盒**：1 天内完成。
