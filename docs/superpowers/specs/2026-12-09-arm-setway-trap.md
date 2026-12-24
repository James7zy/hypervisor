# ARM set/way cache 维护陷入（HCR_EL2.TSW / TVM）

**状态**：已实现（关卡① 架构师裁定；关卡② 第一轮 1 major + 3 minor，已修，复审 approve，2026-12-09；见 D3 与“关卡② 补充”）。
**来源**：路线图 HV-029（Jira HV-272，原 Linear H-170）“set/way cache 维护陷入（HCR_EL2.TSW）与 FWB”。
**时间盒**：1 个工作日（2026-12-09 至 2026-12-10），参考上两片同规模。到期即止。
**架构覆盖**：ARM（`arch/arm64` 的 vmexit、mmu、`sysreg.h`）。AMD / Intel：不适用（x86 的 WBINVD 由各自批次处理）。
**ABI**：不变。
**风险**：R2（改 guest 的 HCR_EL2 与 sysreg 陷入路径；漏模拟一个 TVM 寄存器会让 guest 的 MMU 状态错乱）。

## 选题（架构师裁定）

HV-064 的 ARM 列在 QEMU 上能验收的部分已做完。剩下的 ARM 票里：

| 票 | 能否在 QEMU 上做 | 裁定 |
|---|---|---|
| HV-029 set/way 陷入（HV-272） | 能：QEMU 实现了 TSW / TVM 陷入（`access_tsw`、`access_tvm_trvm`）；HCR_EL2 现在没设 TSW | **本片** |
| HV-013 Stage-2 MemAttr / FWB（HV-274） | MemAttr 已按 `S2_ATTR_*` 设定（直通 MMIO 为 Device-nGnRE）；剩下的“属性与硬件一致”只能在非一致平台上看出来 | 保持随 RK3588 验证 |
| HV-014 安全内存 carveout（HV-131） | 依赖 TF-A 协商接口，QEMU `virt` 无 TF-A carveout | 不做，等 RK3588 |
| OP-TEE 中介（HV-34）、GICv4（HV-114/166） | QEMU 无 OP-TEE 镜像；QEMU 的 GICv4 只是部分模拟 | 不做 |

## 现状（读代码核实）

- `HCR_EL2_GUEST_BASE` = RW|FMO|IMO|AMO|VM|TWI|TID3|TSC，没有 TSW、TVM：guest 的 DC ISW/CSW/CISW 直接作用于本 pCPU 的本地 cache，
  既不影响其他 pCPU，也不到达系统级 cache。guest 用 set/way 关 cache（u-boot、UEFI、部分 RTOS 的惯用法）时，数据可能留在别处的 cache 里。
- `handle_sysreg_trap` 只认 Op0=3 的 ID 组与 GIC CPU 接口；Op0=1 的 DC 指令会落进默认分支被丢弃并打印 unhandled。
- 已有 `cpu_arch_map_ram`（每 pCPU 1 GB 窗口）与 `cpu_arch_dcache_clean`（DC CIVAC 到 PoC）；`s2_table.c` 是纯函数、有 host 测试，但没有遍历叶子的接口。

## 决定

### D1 TSW 常开，TVM 按 vCPU 开关（KVM 的做法）

`HCR_EL2_GUEST_BASE` 加 `HCR_EL2_TSW`（bit 22）。guest 的 DC ISW / CSW / CISW（Op0=1 Op1=0 CRn=7 CRm=6/10/14 Op2=2）陷入后：

- 该 vCPU 的 `hcr_el2` 没有 TVM：把整个 VM 的 Normal-WB 内存 clean + invalidate 到 PoC，然后给该 vCPU 打开 TVM。
- 已有 TVM：什么都不做（上次 flush 后 guest 还没打开 cache，再 flush 没有意义）。

set/way 指令只能作用于一个 cache level 的一行，guest 会对每个 set、每个 way 各发一次；按 VA 整体 flush 一次覆盖整个循环。

### D2 TVM 陷入：写回 guest 的 EL1 寄存器，SCTLR 再判断 cache 开关

TVM 只陷入写。被陷入的 11 个寄存器（SCTLR、TTBR0、TTBR1、TCR、AFSR0、AFSR1、ESR、FAR、MAIR、AMAIR、CONTEXTIDR，Op0=3 Op1=0）
在 EL2 直接 `msr` 写进硬件（guest 的 EL1 状态此时在硬件里，切换时由 `vcpu_arch_save` 保存）。写 SCTLR_EL1 时：
“cache 开着”=`M && C`；前后不同则再 flush 一次整个 VM；新值是开着的就关掉该 vCPU 的 TVM。

判定逻辑放进纯函数 `setway.c`（`setway_on_dc`、`setway_on_sctlr`、`setway_is_dc`、`setway_is_tvm_reg`），host 测试覆盖。
**关卡② 补充**：有 FEAT_TCR2 / SCTLR2 / S1PIE / AIE 的核上 TVM 还会陷入 TCR2、SCTLR2、PIR*、MAIR2/AMAIR2 的写；EL2 既不切换也不模拟它们，所以 ID 过滤把 `ID_AA64MMFR3_EL1` 的 TCRX、SCTLRX、S1PIE、S1POE、AIE 报为没有（与现有“EL2 不切换的特性报为没有”一致）。CPU_ON 起来的次 vCPU 继承 vCPU0 的陷入位，但不继承它的 TVM。

### D3 整 VM flush：遍历 Stage-2 叶子，按 VA clean + invalidate

`s2_table.c` 加 `s2_walk_wb(root, ipa, len, fn, arg)`：在 2 MB 对齐的 IPA 区间内按 IPA 顺序回调每段 MemAttr 为 Normal-WB 的叶子（PA 连续的相邻叶子合并，1 GB 块只报区间内的部分）；Device 与 NC 跳过
（用 Normal 映射去 DC 设备地址会引入推测访问）。返回下一个值得走的 IPA：所在 1 GB 槽未映射时直接跳到槽尾。`stage2_clean_ram(m)` 每次只在 stage-2 锁下走 2 MB IPA，
每段用 `cpu_arch_map_ram` 映射后 `cpu_arch_dcache_clean`，再解除映射；锁在窗口之间放开。

**关卡② 补充**：stage-2 表锁是所有 VM 共用的（MSI 注入 `vits_inject_msi`、DM 内存操作、VM 创建销毁都要拿），整 VM 持锁会让 guest 随意拖住别的 VM，所以改为每 2 MB 一拿一放（票据锁公平，等待者最多等一个窗口）。
~~`ponytail:` 陷入的 vCPU 仍一次做完、不让出本 pCPU（256 MB 在 TCG 上约 1 s），只拖住它自己的 pCPU；有延迟要求的 VM 与使用 set/way 的 guest 共享 pCPU 时改为跨多次返回 guest 分段完成。~~
> 2026-12-24 补：已按这里写的办法改成跨多次返回 guest 分段完成，每次陷入最多 2 MB，两段之间不给 guest 送中断（`ICH_HCR_EL2.En = 0`）；256 MB 在 TCG 上实测 43 ms，不是 1 s（[set/way 分段报告](../../reports/2026-12-24-arm-setway-preempt.md)）。
clean 日志全局最多 64 行，之后打印一行“further set/way cleans not logged”（guest 可以无限触发）。

### 设计模式对照

沿用 `handle_sysreg_trap` 的按编码分派（表驱动 Command）；判定抽成纯函数，与 `id_filter.c` 同样的“陷入路径 + 可测纯函数表”。
Stage-2 遍历用回调（Visitor 的最小形态），不另建迭代器对象。放弃的：把 guest 的 set/way 直接在 EL2 用 set/way 执行（对 SMP 与系统 cache 都不对）。

## 验收

- host：`setway_test`（判定与寄存器表）、`s2_test` 加 `s2_walk_wb`（只报 Normal-WB、合并相邻、跳过 Device、区间裁剪、逐 2 MB 走与整体走字节数相同、跳过空 1 GB 槽、坏参数）、`id_filter_test` 加 MMFR3。`make host-test` 通过。
- QEMU：新 SVM 场景 `setway`：guest 发 DC CISW → hypervisor flush 一次并打开 TVM；再发一次不再 flush；写 SCTLR（不改 M/C）不 flush；
  打开 MMU 与 cache（M|C）→ 关掉 TVM；之后 DC CISW 再次 flush。guest 每步打印，hypervisor 每次 flush 打印一行；`run_svm_test.sh` 新增 `SVM_EXPECT_COUNT`（每行 “N:regex”）数这些行：set/way 2 次、caches on 1 次，KB 数必须非 0。
- `make test`、`make test-linux`、x86 门禁不回退（Linux 不用 set/way，TVM 从不打开）。

## 不做

FWB（QEMU `cortex-a72` 无 FEAT_S2FWB，属 HV-013 的真机部分）；TRVM（读不陷入）；DC 按 VA 的指令（硬件自己经过 Stage-2）；
AArch32 guest 的 set/way（本工程只跑 AArch64 guest）；真机验证（随 RK3588）。
