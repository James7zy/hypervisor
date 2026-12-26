# ARM vGIC：MMIO 随机访问用例

日期：2026-12-12 · 架构：ARM64 · 范围：`tests/svm/cases/vgicfuzz.c`、`Makefile`

## 背景与决定

vGIC 的 GICD/GICR 窗口是每个 guest 都能直接访问的信任边界。到目前为止，每个用例都只按驱动的正常用法访问它；
没对齐的大小、未定义的偏移、别的 vCPU 的帧、任意值，都没有成体系地打过。

决定（2026-12-12）：加一个 SVM 用例，用固定种子的伪随机访问打这两个窗口，并纳入 `make test`。只加测试，hypervisor 不改；
打出问题再另开修复切片。进展记在 epic HV-3。时间盒半天。

## 设计

- VM0（svm profile，2 个 vCPU，只有 vCPU0 在跑，vCPU1 保持 OFF；没有 vITS）屏蔽 IRQ，做 20000 次访问：随机选 GICD（64 KB）
  或整个 GICR 窗口（4 帧 × 128 KB：vCPU0、OFF 的 vCPU1，以及两帧不属于任何 vCPU）；按 1/2/4/8 字节大小对齐；读写各半；写入值随机。
  xorshift 固定种子，失败可以复现。
- GICD 的偏移在 64 KB 里均匀取：已解码的寄存器占得多，按种子重放约 1700 次落在寄存器上。GICR 每帧 128 KB 里只有几十字节
  是寄存器，均匀取几乎打不中（第一版 1 万次里只有 6 次），所以 GICR 先随机选帧和 RD/SGI 页，再八分之五从寄存器偏移表取
  （CTLR、WAKER、PROPBASER、PENDBASER、IGROUPR0、I[SC]ENABLER0、I[SC]PENDR0、I[SC]ACTIVER0、IPRIORITYR、ICFGR0/1，两页都取），
  八分之二在页内前 4 KB 随机，八分之一在整个窗口随机。按种子重放，GICR 约 2300 次落在寄存器字节内，其中约 1700 次被
  实际解码（PROPBASER/PENDBASER 在没有 vITS 时读 0、写忽略），每个解码的寄存器读和写都有，四帧都有。
- 用例因此要求：窗口内任何宽度、任何偏移都被处理（没解码的地方读 0、写忽略，与 KVM 相同），不能给 guest 报 abort。
- 之后像驱动复位那样把 GIC 收拾干净：关 GICD、SPI 32..1019 和 vCPU0 的 SGI/PPI 关使能、清 pending、清 active，重新唤醒
  重分发器，只开 PPI 27。打开 IRQ，先收掉随机访问留下的 pending，再要求 5 次虚拟定时器中断照常到达。
- 禁止输出：`lower-EL exception`、`unexpected exit`、`[hv] BUG`、`unhandled sysreg`、`s2 fault`。
- 设计模式：沿用 SVM 用例的现有形态（`svm_lib`、expect/forbid 文件），不新增结构。

## 验证

- `make test-qemu-vgicfuzz` PASS。
- 变异：`vgicr_mmio_handler` 对 2 字节访问返回失败 → hypervisor 报 `s2 fault` 并停住这个 vCPU，第一行期望就缺失，FAIL。
- 关卡② 第一轮评审 FAIL：GICR 几乎打不中寄存器、收尾漏了 SPI 32..127。两处改正后重跑 PASS，上面的变异仍 FAIL。

## 不做

- 只能抓到崩溃、挂起、未处理的退出和 GIC 状态没法恢复；抓不到 hypervisor 内部的静默越界写。实测：把 GICR 帧号的上界从
  每个 VM 的 vCPU 数（2）放宽到 `NR_CPUS`（4）后，帧 2、3 的寄存器写确实越过 `vgicr[]` 和 `vcpu[]`，写进 hypervisor 自己的数据，
  用例仍然 PASS。要抓这类问题，得在 hypervisor 的 VM 结构里加金丝雀，或在双 VM 配置下检查另一个 VM 的状态，留待以后。
  已由 [GICD/GICR 在 host 上 ASan/UBSan 下随机访问](2026-12-12-arm-vgic-mmio-host-fuzz.md) 补上。
  2026-12-26 补：QEMU 上的 [EL2 入口随机场景](2026-12-26-arm-guest-entry-fuzz.md)（`test-qemu-gfuzz`）断言 VM 的 vCPU 之外的 GICR 帧读为 0，同样的改动在 seed 1 的第 101 步被抓到。
- 用例里的 GICR 窗口大小按 `NR_CPUS` = 4 写死；板子 CPU 数变了要一起改。
- vITS（GITS 寄存器、命令队列、guest 内存里的表）不在本片：它会按 guest 给的地址读写 guest 内存，要先把表的基址限制在
  草稿区，否则 guest 会写坏自己。可作为下一片。已由 [vITS 随机测试](2026-12-12-arm-vits-fuzz.md) 补上。
- ICC_* 系统寄存器不打：它们由 GIC 的虚拟 CPU 接口直接处理，大多不陷入。
