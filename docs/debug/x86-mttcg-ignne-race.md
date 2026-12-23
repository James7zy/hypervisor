# x86：两个 Linux VM 共用 pCPU 时 host 三重故障（QEMU 多线程 TCG 的竞争）

**Linear**：H-260（HV-055）。**结论**：根因在 QEMU 9.2.4 的多线程 TCG（MTTCG），不在我们的 SVM 切换路径。修复在 QEMU 一侧；在 gate 用的 QEMU 带上修复之前，x86 继续不共用 pCPU。**2026-12-16 已解除**：gate 机 D 的 QEMU 带着修复，x86 重新共用 pCPU，见下面的“解除”一节。

## 现象

两个 Linux VM 的 vCPU 钉在同一组 pCPU（0/1）上时，`make test-x86-linux` 多数失败：
- host 刚从 `#VMEXIT` 回到 `svm_run`，在 `vmsave` 上取指缺页（错误码 0x10，CR2 = RIP）；
- 投递 #DF 时读 host IDT 也缺页，于是三重故障。

事后读物理内存，host 页表完好。guest 侧偶尔也崩（取指缺页、`%gs:` 递归缺页）。

## 定位过程

1. **稳定复现**。去掉 `BOARD_LINUX2_VCPU_PCPU`，只启动两个 VM 等它们空闲：3/3 在 10～70 s 内退出（`-no-reboot` 下三重故障就是退出）。
2. **排除我们的代码**：
   - 时间片抢占关掉（`SCHED_QUANTUM_MS` 取 100000）仍崩；
   - 每次进入都 `TLB_CONTROL = 1` 仍崩；
   - host 页表是静态的（`head.S`），每个 pCPU 的 `hsave` / `host_save` 各用各的。
3. **抓现场**。`-d int` 会改变时序，4 次里抓到 1 次。故障时的状态：
   - CR3、CR0、CR4、EFER 都是 host 的；
   - FS / GS / TR 仍是 guest 的，说明 `vmload` host_save 还没执行；
   - 故障地址是 `svm_run` 里的 `vmsave`。
4. **给 QEMU 加打印**（作业目录里的一份 9.2.4 源码副本，没有改系统安装的 QEMU）：
   - 在 `mmu_translate` 的 `do_fault` 处打印，得到 `ptw_idx = 7`（`MMU_NESTED_IDX`）、`hflags2 = 0x40`（`HF2_NPT`）、`HF_GUEST` 清零。也就是 CPU 已经在 host 模式，嵌套分页标志却还开着：host 的页表遍历经过了 guest 的 NPT，读到的 PML4 项是 0。直接按物理地址读，那一项是 `0x123023`。
   - 在 `helper_vmrun` 和 `do_vmexit` 里逐步记录 `hflags2`：`env->hflags2 &= ~HF2_NPT_MASK` 之后读到 `0x10b`，紧接着 `tlb_flush_by_mmuidx` 之后又变回 `0x14b`。这个函数本身不碰 `hflags2`，值被原样写回，说明是别的线程做了一次读-改-写。
   - `-accel tcg,thread=single` 下 3/3 跑满 390 s 不崩。
5. **找到写的人**。`target/i386/tcg/fpu_helper.c` 的 `cpu_set_fpus()` 由 FXRSTOR、XRSTOR、FRSTOR、FLDENV 调用。它在 FPUS_SE 为 0 时调用 `cpu_clear_ignne()`，后者是：

   ```c
   CPUX86State *env = &X86_CPU(first_cpu)->env;
   env->hflags2 &= ~HF2_IGNNE_MASK;      /* 不加锁、非原子，改的是 CPU0 */
   ```

   任何 vCPU 恢复 FPU 状态都会改 **CPU0** 的 `hflags2`，执行线程却是它自己的。这包括 guest Linux 的每次上下文切换，也包括我们的 `x86_fx_load`。CPU0 同时在 `#VMEXIT` 清 NPT、VMRUN 设 NPT、STGI / CLGI 改 GIF 时，这次写回会把它的更新覆盖掉：
   - 留下 NPT：host 三重故障；
   - 丢掉 VMRUN 的 NPT 或 GIF：guest 侧的那些崩溃。

   两个 VM 共用 pCPU 时，VM 切换多，`x86_fx_load` 多，CPU0 的 VMRUN / `#VMEXIT` 也多，窗口重合的概率就高。不共用时只是概率低，竞争仍在。
6. **验证**。把那一行改成“IGNNE 置位时才 `qatomic_and`”，多线程 TCG 下 4/4 跑满 290 s，打印一次也没触发。

```mermaid
sequenceDiagram
    participant C0 as QEMU 线程（CPU0，hypervisor）
    participant C1 as QEMU 线程（CPU1，guest）
    C0->>C0: #VMEXIT：读 hflags2 = 0x14b
    C1->>C1: XRSTOR → cpu_set_fpus → cpu_clear_ignne
    C1->>C0: 读 CPU0 的 hflags2 = 0x14b
    C0->>C0: 写 0x10b（清 HF2_NPT）
    C1->>C0: 写回 0x14b &~IGNNE = 0x14b
    C0->>C0: host 模式但 HF2_NPT 仍置位
    C0->>C0: vmsave 取指经 guest NPT：PML4 项为 0 → #PF → #DF → 三重故障
```

## 处理

**根因在 QEMU，仓库里不改 hypervisor。** gate 的处理试过两条路：

| 方案 | 结果 |
|---|---|
| 测试改用 `-accel tcg,thread=single` | 不可用。即使维持原来的钉法，`test-x86-linux` 3/3、`test-x86-dm` 1/1 都失败：guest 在 `exc_page_fault` 里对 `%gs:` 的访问递归缺页（`ENTRY_TRAMPOLINE stack guard page was hit`），另有若干超时。这是单线程 TCG 下的另一个现象，没有追查，见下面的“未解决” |
| 用打了上面一行补丁的 QEMU，VM1 {0, 1}、VM2 {2, 3} | `test-x86-linux` 2/3 通过，第 3 次停在 GATE_31（hvc 回显：输出到了，结束标记没到，看起来与本问题无关）；`test-x86-dm` 通过；`make test-x86` 9/9 |

所以：
- `board.h` 的 shortcut 保留（VM1 在 pCPU2/3，VM2 在 pCPU4/5；2026-12-16 已解除，见“解除”一节），注释改为真正的根因，并写明解除条件：gate 用的 QEMU 带上修复之后，VM1 回到 {0, 1}、VM2 回到 {2, 3}，同时改 gate 的 topology 两行。
- 换掉系统里的 QEMU（`/usr/local/bin`）、或者向上游报告，都由用户决定。截至 2026-12-03 没有搜到上游的修复。
- 不共用 pCPU 时竞争仍然存在，只是 VM 切换少、窗口少，所以概率低。gate 以前 6/6 通过，不能说明没有竞争。H-289 的偶发失败就是它，见下一节。

QEMU 侧的修复（`target/i386/tcg/sysemu/fpu_helper.c`）：

```c
 void cpu_clear_ignne(void)
 {
     CPUX86State *env = &X86_CPU(first_cpu)->env;
-    env->hflags2 &= ~HF2_IGNNE_MASK;
+    if (qatomic_read(&env->hflags2) & HF2_IGNNE_MASK) {
+        qatomic_and(&env->hflags2, ~HF2_IGNNE_MASK);
+    }
 }
```

修复之后，CPU0 自己做的读-改-写仍可能盖掉这次清除。后果只是 IGNNE 多保持一会儿（MS-DOS 兼容的 FPU 错误路径），CPU0 的 NPT / GIF 不会再被别的线程改动。

## 解除（2026-12-16）

- **条件已满足**：D 上 gate 容器的 `/opt/qemu` 是 9.2.4 加上本文的 IGNNE 修复和 EVENTINJ 修复（[2026-12-04-x86-vmrun-intr-redeliver.md](2026-12-04-x86-vmrun-intr-redeliver.md)；2026-12-16 起还有 amd-iommu 过时总线号的修复，见 [2026-12-16-qemu-amdvi-stale-bus-num.md](2026-12-16-qemu-amdvi-stale-bus-num.md)），所有 QEMU 门禁都在 D 上跑。
- **改动**：VM1 回到 {0, 1}，与 VM0 共用；VM2 回到 {2, 3}；`board-nr-cpus` 从 6 缩回 4，`-smp 4`。缩回是必需的：pCPU4/5 上不会有 vCPU，也就没有 trace 记录，而 x86 Linux 门禁要求每个 pCPU 至少 64 条。
- **验收**：在 D 上 `test-x86-linux` SVM 3/3、VMX 3/3，没有三重故障，也没有 SVM 退出 0x7f；`test-x86-dm` SVM 2/2、VMX 1/1。见[报告](../reports/2026-12-16-x86-shared-pcpu.md)。
- **stock QEMU 仍有竞争**：本机 `/usr/local/bin` 的 stock 9.2 没有修复，作为本机回退路径跑 x86 Linux 门禁时，共用 pCPU 仍会三重故障（按根因判断，本次没有在 stock QEMU 上重跑）。换掉它、向上游报告，仍由用户决定。

## 不共用 pCPU 时的偶发失败（H-289）

**结论**：同一个竞争。现行钉法（VM0 在 pCPU0/1）下，x86 gate 的三种偶发失败都由 CPU0 的 `hflags2` 被别的线程写回旧值引起。仓库里没有可修的代码，处理仍是 gate 用带修复的 QEMU。

### 现象与被盖掉的位

三种现象只涉及 pCPU0，也就是 QEMU 的 `first_cpu`。被盖掉的位不同，现象就不同：

| 现象 | CPU0 上被撤销的更新 | 结果 |
|---|---|---|
| QEMU 以状态 0 退出，hypervisor 没有任何输出（读 pCPU trace 时、VM2 的 ivshmem 步骤） | `#VMEXIT` 清 `HF2_NPT` | host 的页表遍历走 guest 的 NPT，三重故障；`-no-reboot` 下即退出 |
| `[hv] SVM exit 0x7f: vm=0 vcpu=0 ... vCPU parked`（读 trace 时） | VMRUN 之前的 `clgi` 清 GIF（实测） | VM0 的 vCPU0 三重故障（SHUTDOWN）。RIP 停在 8250 的 `in`/`out` 下一条指令，也就是 hypervisor 模拟完端口 I/O 之后第一次 VMRUN。从 GIF 被撤销到 guest 三重故障的具体路径没有追到 |
| 切到 VM2 的控制台时等不到 `hv> ` | `stgi` 置 GIF | pCPU0 带着 GIF = 0 进入 `sti; hlt`，再也不会被唤醒。串口接收靠 pCPU0 上的 10 ms 定时器轮询（`uart_16550.c`），所以控制台整个不响应 |

读 trace、打印大量输出的步骤都会让 VM0 的 vCPU0 频繁做串口 I/O 退出，CPU0 的 VMRUN / `#VMEXIT` 次数随之增加，所以失败多落在这些步骤上。

### 复现：放大竞争窗口

原版 `cpu_clear_ignne` 编译成一条不带 `lock` 的 `andl`，窗口只有几个周期。用不放大的检测版 QEMU 跑一次 gate（148 s 通过），一次竞争也没检测到。检测版改成“读、可选自旋、CAS”。CAS 失败时说明 CPU0 在窗口里改过 `hflags2`：打印一行，再照原版的语义把旧值写回去：

```c
uint32_t old = qatomic_read(&env->hflags2);
/* 自旋 H289_SPIN_NS 纳秒，放大原版 andl 的读-写窗口 */
uint32_t seen = qatomic_cmpxchg(&env->hflags2, old, old & ~HF2_IGNNE_MASK);
if (seen != old) {
    fprintf(stderr, "H289 race: ... %x -> %x ...\n", seen, old & ~HF2_IGNNE_MASK);
    qatomic_set(&env->hflags2, old & ~HF2_IGNNE_MASK);   /* 与原版相同的错误写回 */
}
```

`make test-x86-linux` 的流程不变，只换 QEMU，3 次都在 65 s 内失败，复现了前两种现象：

| 窗口 | 失败 | 失败前最后一次竞争 |
|---|---|---|
| 2 µs | 16 s，QEMU 状态 0 退出，`Triple fault` | `cpu1 clobbers cpu0 hflags2 10b -> 14b`：`#VMEXIT` 刚清掉的 NPT（0x40）被写回。随后 host 在 `0x110052` 取指缺页，`ptw_idx = 7`、`hflags2 = 0x4a`，与 H-260 的现场相同 |
| 500 ns | 47 s，同上 | 同上，`10b -> 14b` |
| 500 ns | 65 s，`SVM exit 0x7f: vm=0 vcpu=0 rip=0xffffffff815ba074` | `cpu1 clobbers cpu0 hflags2 0 -> 1`：host 刚 `clgi` 清掉的 GIF 被写回。RIP 是 `io_serial_in` 里 `in` 的下一条，与开发分支上抓到的那次 `io_serial_out` 同形 |

被盖掉的位里也出现过 `1 -> 0`（`stgi` 置的 GIF 被撤销），这正是第三种现象需要的条件；这几次运行里它没有恰好落在 pCPU0 空闲之前。

### 处理

所有 x86 gate 都按 `PATH` 找 `qemu-system-x86_64`。跑 gate 前，把打了上面那行修复的 QEMU 9.2.4 放在 `PATH` 最前面即可。自己编译、没有 `make install` 的 QEMU 找不到 `bios-256k.bin`，需要包一层脚本加 `-L /usr/local/share/qemu`。

修复版只含那一行修复，不带其他调试代码。用它验收（develop `753272f`，现行钉法）：`make test-x86-linux` 连续 5/5 通过，`make test-x86` 9/9，`make test-x86-dm` 通过。

修复版下 `hvc` 回显超时（上面“处理”表中 H-260 共用 pCPU 时的 GATE_31，以及 `make test-x86-dm` 的 GATE_13）在这 6 次运行里没有出现。它和 GIF 被撤销的关系只是推测，没有抓到现场。

没有采用的做法：
- gate 里遇到失败就重跑：会把真正的回归一起掩盖掉。
- 不让 pCPU0 跑 vCPU：竞争只改 CPU0，这样能绕开，但要改板级拓扑、改 `-smp` 和 gate 的 topology 行，偏离 arm64 的模型，而根因本来就在 QEMU。

## 顺带发现：增量构建不跟随板级参数

排查时，in-tree 的 `build/test-x86` 一度给出确定性的错误结果：
- `io_req start` 返回 `ENODEV`；
- VM2 起不来。

原因是 `obj/common/percpu.o` 还是 12-01 编译的。当时 `percpu[]` 只有 4 项，因为 `board.mk` 在 `3135625` 把 `CONFIG_NR_CPUS` 从 4 改成 6 时，`-D` 参数的变化不会触发重新编译，pCPU4/5 的 per-CPU 数据就写出了数组。全新构建没有这个问题。它单独立票处理，不放进本票。

## 未解决

- 单线程 TCG 下 guest 的 `%gs:` 递归缺页，在共用与不共用 pCPU 时都出现。没有追查，所以不知道问题在 QEMU 的轮转调度还是在我们这边。H-317 在多线程 TCG 下找到了同样现场的根因（QEMU 的 `helper_vmrun` 留下 `exception_index` 残值，遇到 `exit_request` 就把注入的中断再投递一次），推断这里是同一个原因，见 [2026-12-04-x86-vmrun-intr-redeliver.md](2026-12-04-x86-vmrun-intr-redeliver.md)。

## 教训

- host 状态在 `#VMEXIT` 后“凭空”坏掉、内存却完好时，先怀疑模拟器自己的状态。在 QEMU 的页表遍历失败处打印 `ptw_idx` 和 `hflags2`，两次运行就能定位。
- `thread=single` 能消除、多线程必现的问题，基本可以确定是模拟器内部的线程竞争。下次先跑这一组对照。
- 加 `-d int` 后不再复现的问题，用环形缓冲记录、出错时再打印，不要全量记日志。
- 已知竞争、但现场太少：把读和写之间的窗口人为拉长（自旋几百纳秒），同时打印每次撞上的竞争。偶发失败会变成一分钟内必现，失败前最后一行就说明撤销了哪一位（H-289）。
- 偶发失败只出在 pCPU0 / VM0 的 vCPU0 上，而 QEMU 有 `first_cpu` 专属的代码路径时，先查这些路径。

> 2026-12-23 补：另有一个只在 svm 上出现、大约 1/500 的启动卡住，未确认是不是同类的 TCG 竞争，作为候选记在 [svm-smp-boot-hang](../superpowers/specs/2026-12-23-svm-smp-boot-hang.md)。
> ~~2026-12-23 再补：这个卡死已经复现（1/800），现场是 VM2 的一个 vCPU 在 `csd_lock_wait` 里自旋，等的 vCPU 一直没有被调度，更像是 hypervisor 的调度或唤醒问题，不像 TCG；见该 spec 的补记。~~
> 更正（2026-12-23）：这个判断站不住。「等的 vCPU 没被调度」只是推断；VM2 计数不动，也不能说明 pCPU2 没有收到 tick（svm 的 INTR 退出不计数）。hypervisor 一侧的审计也没有找到窗口。之后又找到了下面这个同族的 QEMU 竞争，启动卡死很可能就是它，但还没有确认。

## 同族的第二个竞争：`interrupt_request` 的 VIRQ 位（2026-12-23）

**结论**：QEMU 9.2.4 的 `target/i386/tcg/sysemu/svm_helper.c:406`（`helper_vmrun` 里的 `|= CPU_INTERRUPT_VIRQ`）在 vCPU 线程里、不持 BQL，对 `cs->interrupt_request` 做非原子的读-改-写。

- `:830`（`do_vmexit` 里的 `&= ~CPU_INTERRUPT_VIRQ`）也是非原子的，但它持着 BQL：`do_vmexit` 只经 `x86_cpu_do_interrupt`（seg_helper.c:120）进入，后者由 `cpu_handle_exception` 在 `bql_lock()` 里调用（accel/tcg/cpu-exec.c:751-752）。所以它不会和主线程竞争，补丁把它也改成原子操作，只是无害的预防。

同一时刻，主线程的 APIC 定时器回调在 BQL 下置 `CPU_INTERRUPT_POLL`（`system/cpus.c:258`，`generic_handle_interrupt`）。两边交错时，POLL 被写回的旧值盖掉。结果是这个 CPU 的 LAPIC 已经把中断挂进 IRR，QEMU 却不知道有中断要处理，CPU 停在 `hlt` 里再也不醒。

和上面的 IGNNE 一样，都是一个线程对共享位字做了非原子的读-改-写。不同之处在于：那次被盖掉的是 `hflags2`，这次是 `interrupt_request`。QEMU 11.1.4 已经改成原子操作（`svm_helper.c:407` 的 `cpu_set_interrupt`、`:834` 的 `cpu_reset_interrupt`）。

**怎么认出来**（hv shell 的 `sched` 加 QEMU monitor）：

- QEMU 寄存器：卡住的 CPU 在 hypervisor idle 的 `sti; hlt` 之后，`HLT=1`，RFL=0x202（IF=1）；
- `info lapic N`：LVTT 向量 32 没有屏蔽，`current_count = 0`（已到期），`IRR 32`，ISR 为空；
- `sched`：这个 pCPU 的 `ticks` 在两次采样之间不动，`slice`/`next` 是 `late` 而且越来越大；
- 给这个 CPU 一次新的中断请求就能恢复：往 VM 串口发一个换行，hypervisor 唤醒 vCPU 并用 IPI kick 这个 pCPU，`ticks` 立刻又涨起来。这也排除了 GIF 被留成 0 的可能。

**复现**：VM2 的 CPU 下线和上线，用 gate 自己的 `cpu_hotplug` 逐条发命令，大约每 100 轮卡一次。在 guest 里用紧循环做，4 万轮一次也没卡，因为 pCPU 很少进入 idle 的 `hlt`。vmx（KVM 嵌套）跑 600 轮、QEMU 11.1.4 跑 400 轮，都是 0 次。详见 [svm-hang-sched-dump](../superpowers/specs/2026-12-23-svm-hang-sched-dump.md)。

**补丁**（`hv-artifacts/qemu-ignne-fix/virqrace-svm-interrupt-request.patch`，打在 gate QEMU 已有的三个补丁之上）：

```c
     if (ctl_has_irq(env)) {
-        cs->interrupt_request |= CPU_INTERRUPT_VIRQ;
+        qatomic_or(&cs->interrupt_request, CPU_INTERRUPT_VIRQ);
     }
 ...
-    cs->interrupt_request &= ~CPU_INTERRUPT_VIRQ;
+    qatomic_and(&cs->interrupt_request, ~CPU_INTERRUPT_VIRQ);
```

`generic_handle_interrupt` 自己的 `|=` 仍然不是原子操作，但它在 BQL 下执行。9.2.4 的 i386 TCG 代码里，不持 BQL 写 `interrupt_request` 的只找到 :406 这一处；accel 公共代码没有逐一审计。

**前后对比**（D，`cpu_hotplug` 方式，`rk3588-gates/sdump/gate/hp/`）：

| QEMU | 轮数 | 卡住 |
|---|---|---|
| 旧 `aac74195`（三个补丁） | 约 160（每次遇到第一次卡住就停） | 2 |
| 新 `b0ac6e0e`（再加这个补丁） | 600 | 0 |

把 RED 期间的数据合起来，旧版大约每 90 轮卡一次，600 轮一次都不卡的概率约 0.14%。之后在新 QEMU 上跑了 730 次启动，0 次卡死，但按启动卡死原来的速率这本来就是预期结果，说明不了它的原因。D 上旧的二进制留作 `qemu-system-x86_64.pre-virqrace`。本机和 GitHub CI 的 QEMU 没动。

**和启动卡死的关系**：很可能吻合，只在 svm（TCG）上出现、多个 pCPU 停在 idle 的 `hlt` 里。但 hang 236 没有采 `info lapic`，而且那次卡住的 pCPU2 在 guest 里（`HLT=0`），不在 idle 里，所以还不能认定是同一个问题。这一处不同也不一定排除它（**假设**）：被等的 vCPU 可能在 pCPU3 上（VM2 的 vCPU1、vCPU3 都在那里），pCPU3 当时停在 hv idle 的 `hlt` 里，可能就是它丢了唤醒。gate 现在超时时会自动采 `sched` 和 `info lapic`，下次出现时就能判断。
