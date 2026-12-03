# x86：两个 Linux VM 共用 pCPU 时 host 三重故障（QEMU 多线程 TCG 的竞争）

**Linear**：H-260（HV-055）。**结论**：根因在 QEMU 9.2.4 的多线程 TCG（MTTCG），不在我们的 SVM 切换路径。修复在 QEMU 一侧；在 gate 用的 QEMU 带上修复之前，x86 继续不共用 pCPU。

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
- `board.h` 的 shortcut 保留（VM1 在 pCPU2/3，VM2 在 pCPU4/5），注释改为真正的根因，并写明解除条件：gate 用的 QEMU 带上修复之后，VM1 回到 {0, 1}、VM2 回到 {2, 3}，同时改 gate 的 topology 两行。
- 换掉系统里的 QEMU（`/usr/local/bin`）、或者向上游报告，都由用户决定。截至 2026-12-03 没有搜到上游的修复。
- 不共用 pCPU 时竞争仍然存在，只是 VM 切换少、窗口少，所以概率低。gate 以前 6/6 通过，不能说明没有竞争。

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

## 顺带发现：增量构建不跟随板级参数

排查时，in-tree 的 `build/test-x86` 一度给出确定性的错误结果：
- `io_req start` 返回 `ENODEV`；
- VM2 起不来。

原因是 `obj/common/percpu.o` 还是 12-01 编译的。当时 `percpu[]` 只有 4 项，因为 `board.mk` 在 `5f7119e` 把 `CONFIG_NR_CPUS` 从 4 改成 6 时，`-D` 参数的变化不会触发重新编译，pCPU4/5 的 per-CPU 数据就写出了数组。全新构建没有这个问题。它单独立票处理，不放进本票。

## 未解决

- 单线程 TCG 下 guest 的 `%gs:` 递归缺页，在共用与不共用 pCPU 时都出现。没有追查，所以不知道问题在 QEMU 的轮转调度还是在我们这边。需要时另行立票。

## 教训

- host 状态在 `#VMEXIT` 后“凭空”坏掉、内存却完好时，先怀疑模拟器自己的状态。在 QEMU 的页表遍历失败处打印 `ptw_idx` 和 `hflags2`，两次运行就能定位。
- `thread=single` 能消除、多线程必现的问题，基本可以确定是模拟器内部的线程竞争。下次先跑这一组对照。
- 加 `-d int` 后不再复现的问题，用环形缓冲记录、出错时再打印，不要全量记日志。
