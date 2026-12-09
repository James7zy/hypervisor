# AMD 跟进：x86 的外部中断 trace 事件，与 arm64 对齐

**状态**：实现完成、自测通过，待关卡②（架构师）。分支 `feat/svm-intr-trace`，基于 develop `0b28fa6`。
**Linear**：H-287。
**架构覆盖**：AMD（x86 SVM）。不涉及 arm64 与 Intel/VMX。
**时间盒**：半天。到期没做完的记成已知缺口。
**风险**：R1。中断入口多一次 `trace_2l`（debug 构建；已有的 try-lock 让它在任何上下文都安全），gate 的事件集合多一种。

## 现状（`grep` 核实）

- **事件定义**（`include/trace.h`）：`TRACE_VMEXIT_EXTERNAL_INTERRUPT` 0x10001，`e` = 物理中断。`hyper_trace` 的
  `trace_format.py` 的 `EVENTS` 已有 0x10001（`external interrupt {e}`），`tests/svm/cases/sbuf.c` 也已接受它：解码不用改。
- **arm64**：`arch/arm64/irq/irq_handler.c` 的 `el2_irq_handler` 在 `gic_ack_irq()` 之后、任何分支之前
  `trace_2l(TRACE_VMEXIT_EXTERNAL_INTERRUPT, intid, 0)`——记在物理中断分发处，不在退出分发的 switch 里。
- **x86 的物理中断分发**：所有 ≥ 32 的 IDT 门经 `entry.S` → `x86_exception`（`common/cpu.c`）→ `x86_irq(vector)`
  （`common/lapic.c`），由它按向量分到 spurious、IOAPIC 的 GSI 向量、定时器、kick。SVM 的 `SVM_EXIT_INTR`（0x60）
  只在退出处 `sti; nop; cli` 让挂起的中断进 `x86_irq`；空闲时的 `sti; hlt; cli` 也进同一处。向量就是 `x86_irq` 的参数。
- **x86 原有探针**：只有 `svm.c` 的 `TRACE_VM_EXIT(EXITCODE, RIP)` 和通用 `hypercall_dispatch` 的 `TRACE_VMEXIT_VMCALL`
  （H-285 spec 的“不做”里记了这一缺口和触发条件）。
- **gate**：`tests/run_x86_linux_test.py` 的 HSM-011/AMD 检查要求事件集合正好是 `{0x10, 0x10012}`。
- **镜像**：hypervisor 由 make 编出，`run_x86_linux_test.py` 用 `-kernel $X86_HV_ELF` 加载；initramfs 里没有它，镜像不用重建。

## 决定

- **D1 探针放在 `x86_irq` 入口**：`trace_2l(TRACE_VMEXIT_EXTERNAL_INTERRUPT, vector, 0)`，在 spurious 判断之前，
  与 arm64 在 ack 之后、分支之前的位置同义（arm64 也记 spurious 的 INTID）。不放进 `svm.c` 的 `case SVM_EXIT_INTR`：
  那里拿不到向量，而且会漏掉空闲时收到的中断。`x86_irq` 在 `arch/x86/common`，VMX 后端将来同样经过它。
- **D2 gate 的事件集合改为正好 `{0x10, 0x10001, 0x10012}`**，退出码检查（含 0x60、≤ 0x400）与 hypercall 的 vmid 检查不变。
- **D3 GoF 对照**：没有新结构，复用已有的 `trace_2l` 探针写法（ACRN `TRACE_2L`）。

## 不做

- 其他 trace 事件；arm64 的任何改动；`hyper_trace` 解码（已支持 0x10001）。
- gate 不检查 0x10001 的 `e` 取哪些向量：票面只要求事件种类。
- x86 的 release 构建：x86 目前没有可链接的 release 配置（`vm_configs.c` 对无 `CONFIG_DEBUG_UART` 的 x86 板子 `#error`），
  只核对目标文件（见“结果”）。

## 验证

- `make host-test`、`make test-x86`、`make test-x86-linux`、`make test-x86-dm`，一次只跑一个 QEMU。
- `make test`：不跑。arm64 与通用代码没改。
- 去掉 `CONFIG_DEBUG_UART` 编 x86：`lapic.o` 里不应有 `trace_2l` 引用。
- **变异**：删掉新加的 `trace_2l`，`make test-x86-linux` 应失败；跑完恢复。

## 结果

2026-12-03，TCG（`/dev/kvm` 不可用），钉住的 x86 镜像（sha256 校验 OK）。

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0 |
| `make test-x86` | 退出码 0，9 个 `x86 test: PASS` |
| `make test-x86-linux` | 退出码 0，`x86 Linux PASS` |
| `make test-x86-dm` | 退出码 0，`x86 DM PASS` |
| `make test` | 未跑（见“验证”） |
| 无 `CONFIG_DEBUG_UART` 的 x86 编译 | `make -k` 下除 `vm_configs.c` 的既有 `#error` 外都编过；`lapic.o`、`svm.o` 的 `trace_2l` 引用都是 0；debug 构建的 `lapic.o` 有 `U trace_2l` |

gate 输出：

```
HSM-011/AMD: trace pCPU0 14621, pCPU1 14215, pCPU2 4145, pCPU3 4093, pCPU4 4137, pCPU5 4157 entries in 2 s; first/last 64 per pCPU well-formed, monotonic; events 0x10 0x10001 0x10012, exit codes 0x60 0x64 0x72 0x78 0x7b 0x7c 0x81 0x400
```

**变异**：删掉 `x86_irq` 里的 `trace_2l` 后 `make test-x86-linux` 退出码 2，在事件集合断言处失败：

```
AssertionError: [(16, 96), (16, 100), (16, 114), (16, 120), (16, 123), (16, 124), (16, 129), (16, 1024), (65554, 0)]
```

恢复后源文件与改动版相同。

**已知缺口**：没有在真机上跑过。

**时间盒**：半天内完成。
