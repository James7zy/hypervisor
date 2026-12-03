# XL-016：性能基线

**状态**：实现完成，gate 全部通过，待关卡②（2026-12-03）。
**Linear**：H-216。**架构覆盖**：arm64（QEMU `virt`）。x86（TSC）不在本片范围，记为 AMD/Intel 后续。
**时间盒**：半天（12-03）。到期没做完的部分记成已知缺口。
**报告**：[2026-12-03-xl016-perf-baseline.md](../../reports/2026-12-03-xl016-perf-baseline.md)。

## 目标

给五条关键路径一个可重复的基线，之后每个批次结束时重测、对比，回归不再无声；AMD 移植时有可对照的数字：

1. hypercall 往返；
2. MMIO trap 往返（hypervisor 模拟的设备）；
3. io_req 往返，含到 Service VM 处理函数的 upcall；
4. 虚拟中断注入延迟（触发到 guest 处理函数入口）；
5. 上下文切换（两个 vCPU 共用一个 pCPU）。

QEMU TCG 上的数字只用于相对比较。

## 现状（`git grep` 核实）

- **没有任何基线**：`git grep -n "PERF \|bench" Makefile tests/` 在本片之前无结果。
- **CNTVCT 已在 SVM 用例里用作时钟**：`hcall.c`、`ioreq.c`、`mmio_fwd.c`、`throttle.c` 等各自有 `now()`（`isb; mrs CNTVCT_EL0`）。
  `vtimer.c` 注释与 `hypervisor/arch/arm64/guest/vm.c` 的 `v->arch.cntvoff = 0`：**所有 vCPU 的 CNTVOFF 都是 0**，同一 VM 的两个 vCPU
  读到的是同一个时钟（ctxsw 指标依赖这一点）。
- **可直接复用的路径**：
  - `HC_VERSION` 在 hypercall 表里是 `HC_ROLE_ANY`（`common/hypercall/hypercall.c`），普通 guest 也能调用；
  - PL011 FR（`0x09000018`）由 hypervisor 的 vuart 模拟（`svm_lib.c` 的 `svm_putc` 每个字节都读它）；
  - `mmio_fwd` 用例已证明 VM1 读 `0x09010000`（svm_dual 下未登记）会经 `mmio_forward()` 发布到 VM1 的 io_req 页并阻塞，
    直到 Service VM `HC_IO_REQ_DONE`；`mmio_forward()` 发布后调用 `vm_service_upcall()`，向 VM0 脉冲 SPI 96（`BOARD_HSM_UPCALL_IRQ`）；
  - 虚拟定时器 PPI 27 在 EL2 被接收后由 `irq_handler.c` 以 HW 关联注入（`vgic_inject_hw`），CNTV_CVAL 就是精确的触发时刻；
  - `svm_ctxsw` profile 把 VM0 的两个 vCPU 都放在 pCPU0，WFI 在有其他 vCPU 排队时陷入并让出（`vmexit.c` `handle_wfx` 的 (2)）。
- **QEMU 运行方式**：`run_svm_test.sh` 固定 10 s 超时；guest 的 `HC_GUEST_DONE` 只停自己的 pCPU，QEMU 靠超时结束。
- **ADR-0009**：`make test` 是 pass/fail 门；时间数字在 TCG 上不能作 pass/fail，所以基线不进聚合。

## 决定

### 全部从 guest 测，不加 hypervisor 钩子

五个指标都能在 guest 里用 CNTVCT 两次读数之差得到，**没有新增 hypervisor 代码**。每次采样 `isb; mrs CNTVCT_EL0` 读两次，差值单位是计数器 tick；
ns 由 CNTFRQ 换算。读数本身的开销（一次 isb + mrs）包含在每个样本里，没有扣除。

| 指标 | profile / 位置 | 起点 | 终点 |
|---|---|---|---|
| `hcall` | svm_dual，VM1（独占 pCPU2） | `hvc` 之前 | `HC_VERSION` 返回之后 |
| `mmio` | 同上 | 读 PL011 FR 之前 | 读完之后（vuart 在 EL2 模拟） |
| `virq` | 同上，guest 自旋不 WFI | CNTV_CVAL（定时器到期时刻，50 µs 后） | `svm_irq_handler` 第一条读数 |
| `ioreq` | 同上，VM0 是 Service VM | 读 `0x09010000` 之前 | 读完之后（拿到 VM0 填的值） |
| `ctxsw` | svm_ctxsw，VM0 两个 vCPU 共用 pCPU0 | 一方 WFI 前记下的时间 | 另一方从自己的 WFI 返回后 |

- **样本数**：每个指标先丢 100 个热身样本，再取 2000 个；guest 里插入排序后取 min、median（`s[n/2]`）、p99（最近秩 `s[ceil(0.99n)-1]`）。
- **虚拟中断用定时器而不是 SGI/`HC_VM_IRQLINE`**：定时器的触发时刻是精确已知的 CVAL，不需要跨 VM 对时；它走的是“物理中断到 EL2 → HW 关联注入”这条
  设备中断的主路径。跨 pCPU 的软件注入（`virq_pulse` + kick）已经包含在 `ioreq` 的 upcall 里。
- **Service VM 在 WFI 里等 upcall**：像 HSM 线程那样空闲，而不是自旋轮询；所以 `ioreq` 包含 VM0 的唤醒时间。
- **ctxsw 用同一 VM 的两个 vCPU**：两个 VM 之间没有共享内存，无法交换时间戳；切换路径相同（`vm.c` 不论是否同 VM 都重写 VTTBR 并做 TLBI）。
  时间片抢占若落在“记时间”与 WFI 之间，会多出一个离群样本（约两次切换），只影响尾部。

```mermaid
sequenceDiagram
    participant G as VM1 vCPU0（pCPU2）
    participant H as EL2（data_abort_mmio.c）
    participant P as VM1 的 io_req 页
    participant S as VM0（Service，pCPU0，WFI）
    G->>G: t0 = CNTVCT
    G->>H: ldr [0x09010000]（Stage-2 abort）
    H->>P: io_req_publish（PENDING）
    H->>H: vCPU → BLOCKED_IO
    H->>S: vm_service_upcall：SPI 96 + kick pCPU0
    S->>S: 唤醒，svm_irq_handler
    S->>P: value = 魔数，processed = COMPLETE
    S->>H: HC_IO_REQ_DONE(vm1, vcpu0)
    H->>G: 写回 Rt，唤醒（kick pCPU2）
    G->>G: t1 = CNTVCT，样本 = t1 - t0
```

### 输出与判定：`make bench`

- 每个指标一行 `PERF <name> n=<n> min=<ticks> median=<ticks> p99=<ticks> freq=<CNTFRQ>`，由 `svm_lib.c` 的 `svm_perf_report()` 打印。
  VM0 在测量期间不输出，保证 VM1 的行完整。
- `make bench`：两次 QEMU 启动（svm_dual 跑 `bench`，svm_ctxsw 跑 `bench_ctxsw`），各 10 s（guest 不关机，`timeout` 的 124 是正常结束，
  其他退出码让目标失败）；日志留在 `build/bench/`。
- **最小 oracle**（`tests/check_perf_output.sh`）：五个指标各有一行、`n ≥ 1000`、`0 < min ≤ median ≤ p99`、`freq > 0`，否则失败；**没有绝对阈值**。
  它同时打印 tick 与 ns。`ioreq` 读回的值不是 VM0 填的魔数时，guest 不打印这一行，于是失败。
- **不进 `make test`**（ADR-0009）：`make test` 的场景数不变。oracle 自己的单测 `tests/check_perf_output_test.sh` 接入 `make host-test`。

### GoF 对照

- 没有引入模式：一个打印函数 + 一个 awk 检查脚本。`svm_perf_report()` 放进已有的 `svm_lib.c`（所有用例共享的运行时），
  沿用 `check_svm_output.sh` + `_test.sh` 的检查器/自测结构。
- **Template Method**（一个通用“测量循环”骨架，五个指标填钩子）：放弃。五个循环各 5 行，起点终点各不相同（`virq` 的起点是 CVAL，
  `ctxsw` 跨两个 vCPU），抽骨架只会多一层函数指针。

## 不做

- **x86（TSC）**：本片只做 arm64。AMD/Intel 的对应做法：x86 测试 guest 用 `rdtsc`（`lfence; rdtsc`）测同样五项，频率取 CPUID 0x15/标定；
  触发条件：AMD 批次需要对照数字时另开票。
- **真机**：只在 QEMU TCG 上测过；RK3588 上的数字等板子可用时重测（同一个 `make bench` 流程需要能在板上启动的运行脚本）。
- **跨 VM 的上下文切换**、**`HC_VM_IRQLINE` 跨 VM 注入延迟**：需要两个 VM 共用时间戳（共享页或约定时刻），本片不做；
  路径分别被 `ctxsw` 与 `ioreq` 的 upcall 覆盖。
- **读数开销校准**（空样本）：没有扣除；所有指标包含同一份开销，相对比较不受影响。
- **自动对比上一次结果**：每个批次结束时手动跑 `make bench` 三次并追加到报告；没有存档格式或阈值。

## 验证

- `make host-test`：含 `check_perf_output_test.sh`（8 项：带前缀与 `\r` 的行能解析、数字按数值比较、缺指标、min 为 0、p99 < median、n < 1000、
  缺 freq、好行中夹一条坏行）。
- `make test`：4 项静态检查 + 38 个 QEMU 场景，数量不变。
- `make bench` 连跑 3 次，数字进报告。
- 变异：删掉一个指标的 `svm_perf_report()` 调用 → `make bench` 失败；恢复。
- `make test-x86`：不需要。本片只改 `tests/svm/`（arm64 guest）、`tests/check_perf_output*.sh` 与 Makefile 的 `bench`/`SVM_CASES`/`host-test`
  行，没有碰通用代码，也不影响 x86 目标。

## 结果

数字（三次连续运行）与方法细节见[报告](../../reports/2026-12-03-xl016-perf-baseline.md)。三次的 min（tick，1 tick = 16 ns）：
hcall 90–97，mmio 95–102，virq 338–346，ioreq 1046–1061，ctxsw 1050–1070。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`check_perf_output PASS (8 checks)` |
| `make test`（4 项静态检查 + 38 个 QEMU 目标，列表未改） | 退出码 0；唯一的 FAIL 行是 pause-fault 有意的反向判定 |
| `make bench` × 3 | 三次退出码 0，五个指标全部 PASS |
| 变异：删掉 `mmio` 的 `svm_perf_report()` | `make bench` 退出码 2（`FAIL: no PERF mmio line`），已恢复 |
| 变异：VM0 填错 io_req 的值 | `make bench` 退出码 2（`FAIL: no PERF ioreq line`），已恢复 |
| `make test-x86` | 未跑（理由见“验证”） |

实现中遇到一处：guest 写 `ICC_DIR_EL1` 时，`vmexit.c` 按已有的 `ponytail:` 注释丢弃它并打印一行 `unhandled sysreg`，
每个样本一行（2100 行）。bench 改为 `ICC_CTLR_EL1 = 0`（EOI 即 deactivate，与 `throttle` 用例相同），不写 DIR；没有新缺口。

**已知缺口**：x86/TSC 基线；真机；跨 VM 切换与 `HC_VM_IRQLINE` 注入延迟；读数开销未扣除（见“不做”）。
