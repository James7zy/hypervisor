# HV-028/ARM：SMMUv3 后端

**状态**：实现完成，gate 已跑，等待关卡②（2026-12-03）。
**Linear**：H-232（HV-Extended）。**架构覆盖**：ARM（qemu_virt）。通用层（`common/mm/iommu.c`）不改；`vm_configs.c` 只多了两个板级宏的展开，x86 不定义这两个宏。
**时间盒**：1 天（12-03）。到期没做完的部分记成已知缺口。

## 现状（`git grep` 核实）

- `iommu_arch_*` 的 ARM 实现是 `arch/arm64/guest/vm.c` 里的 stub：`present` 返回 false，所以 `iommu_assign` 拒绝一切。
- AMD-Vi 后端（`arch/x86/svm/amd_iommu.c` + `amdvi_tbl.c`）是要照着做的样子：启用前先把所有请求方挡住；每个 VM 一个域，用自己的页池；
  命令批次以等待结束，等待失败就停机；pCPU0 上用 100 Hz 定时器轮询事件。
- x86 在 `vm_arch_create` 的最后按 `vm_config_arch.pt[]` 调 `iommu_assign`。ARM 没有对应的配置，也没有调用点。
- ARM 没有 PCI 代码：没有枚举、BAR 分配和配置空间模拟（这些属于 HV-027/ARM、DM-012/ARM）。设备窗口 `dev_win` 能把任意 4 KB 对齐的 MMIO 区间映射进 VM 的 Stage 2。
- hypervisor 不读设备树（`hypervisor_main` 丢掉 `x0`），所有板级设备都写在 `board.h` 里。
- QEMU 9.2.4：virt 加上 `iommu=smmuv3` 后，在 `0x09050000` 有一个 SMMUv3，只翻译 PCIe 根复合体上的设备，StreamID 就是 RID。
  9.2 的 virt 设 `stage=nested`，所以 Stage 1 和 Stage 2 都有；9.1 及以前的机器类型只有 Stage 1。
  `STE.S2R` = 1 时，Stage-2 故障会写进 event 队列（`hw/arm/smmuv3.c` 的 `PTW_RECORD_FAULT`）。

## 决定

照 AMD-Vi 的样子，在 `arch/arm64/iommu/` 里实现 `iommu_arch_*`。格式部分放在不含汇编的 `smmuv3_tbl.c`，host 测试覆盖；寄存器和命令放在 `smmuv3.c`。

| 项 | 做法 |
|---|---|
| 找到 SMMU | 编译期选项 `CONFIG_ARM_SMMUV3`，加板级常量 `BOARD_SMMUV3_BASE`；不读设备树（理由见下） |
| 能不能用 | `smmu_idr_unusable`：必须有 Stage 2、AArch64 小端表、4 KB 粒度、≥ 40 位输出、一致性访问（COHACC）；表和队列不能是固定的，容量要够。不满足就打印原因，SMMU 原样不动，`present` = false |
| 启用 | 先 `GBPA.ABORT`，再关 `CR0`；256 项线性流表全部写成 abort（`V` = 1，`Config` = 0）；CR1 设为 WB、内部共享；`CR2.RECINVSID`、`PTM`；命令队列 4 KB、event 队列 4 KB；先开命令队列，发 `CFGI_ALL` + `TLBI_NSNH_ALL` + `SYNC`，再开 event 队列，最后开 `SMMUEN` |
| 域 | 每个 VM 一份 Stage-2 表，格式和 CPU 的一样（`s2_table.c` 的 `s2_map` / `s2_teardown`），用自己的 32 页池；S2VMID = VM id + 1；STE 里的 S2 参数就是 CPU 的 VTCR（T0SZ 25、SL0 1、4 KB、PS 40 位） |
| `map` | `s2_map`（Normal WB、读写、XN）；不发 TLBI，因为还没有设备接着 |
| `unmap_all` | `TLBI_S12_VMALL(vmid)` + `SYNC`，然后拆表、释放根页 |
| `attach` | STE 先写 qword 1–7（`Config` 为 abort 时，SMMU 不看这些字段），再写 qword 0（`Config` = S2 only，`S2R` = 1）；`CFGI_STE` + `SYNC`。StreamID ≥ 256 返回 -1 |
| `detach` | qword 0 写回 abort；`CFGI_STE` + `SYNC` |
| 等待 | `CMD_SYNC`（CS = 0），轮询 `CMDQ_CONS` 追上 `PROD`；遇到 `CONS.ERR`、`GERROR.CMDQ_ERR` 或超时就停机（与 AMD-Vi 相同：不能在 SMMU 还可能遍历的时候释放表） |
| 故障 | pCPU0 上 100 Hz 轮询 event 队列；`F_TRANSLATION` 到 `F_PERMISSION` 交给 `iommu_fault`；其他事件限流打印；队列溢出时打印一次并确认 |
| 调用点 | `vm_arch_create` 按 `vm_config_arch.pt_sid[]` 调 `iommu_assign`；失败时 `iommu_vm_release`、`ptdev_release_vm`、`stage2_destroy`，VM 不启动（与 x86 的 `pt_undo` 相同）。销毁时由通用层的 `iommu_vm_release` 释放 |

```mermaid
sequenceDiagram
    participant B as cpu_arch_init（pCPU0）
    participant S as smmuv3.c
    participant H as SMMUv3
    participant C as vm_arch_create（VM1）
    participant I as iommu.c
    B->>S: smmuv3_init()
    S->>H: 读 IDR0/1/5，不满足就打印原因并返回
    S->>H: GBPA.ABORT，CR0 = 0，流表全部 abort
    S->>H: CMDQEN，CFGI_ALL + TLBI_NSNH_ALL + SYNC，EVTQEN，SMMUEN
    S->>S: 启动 100 Hz event 轮询
    C->>I: iommu_assign(VM1, pt_sid[0])
    I->>S: map(VM1, mem_base → ram_pa)：s2_map 到自己的池
    I->>S: attach(VM1, sid)：STE qword 1–7，再写 qword 0，CFGI_STE + SYNC
    Note over H: 设备 DMA 不在域里 → F_TRANSLATION 写进 event 队列
    S->>I: 轮询时调 iommu_fault(sid, addr, write)
```

**为什么不读设备树**：QEMU 以 ELF 启动 hypervisor 时，只在 RAM 起点放 DTB，而且要求它放得进 `0x40000000`–`0x40080000` 这 512 KB。
virt 的 DTB 约 1 MB，放不进去，QEMU 就不放（实测 `info roms` 里没有 dtb）。SMMU 不存在时访问它的寄存器会触发外部中止，所以也没法直接探测。
因此改用静态描述，和本工程其他板级设备一样。代价是：打开 `CONFIG_ARM_SMMUV3` 的构建必须跑在有 SMMU 的机器上。
默认构建不打开，行为与之前完全一样。设备树解析建票时，改为从设备树读取。

**测试 profile `svm_smmu`**（只给 `test-qemu-smmu` 用）：

- VM1 拿到 00:02.0 的 edu：设备窗口是它的 ECAM 页（`highmem-ecam=off` 时 ECAM 在 4 GB 以下）和 1 MB BAR 窗口，`pt_sid = { 0x10 }`。
- VM0 拿到 00:03.0 的 edu：同样的两个窗口，但没有 StreamID。
- 因为没有配置空间模拟，guest 直接写 BAR 和命令寄存器。这只是测试用的配置，不是直通的设计；HV-027/ARM 会用配置空间模拟替换它。

GoF 对照：

- **Bridge**（选用）：`iommu_arch_*` 就是 ADR-0043 已有的接缝，本票只换掉 ARM 那一侧的实现。
- **Strategy / 运行期 ops 表**（不用）：同一时刻只有一种 IOMMU，编译期选择（ADR-0032）。
- **复用**：域表直接用 `s2_table.c`（与 CPU 的 Stage 2 是同一格式，但每个 VM 各建一份表，ADR-0043）。
  `pt_sid[]` 照 `pt_spi[]` 和 x86 的 `pt[]` 那样写成静态配置表。轮询事件的方式和停机规则照抄 AMD-Vi。没有引入新模式。

### 不做

- **RK3588 的 Rockchip IOMMU**：按票面要求不做。
- **两级流表 / 总线 0 以外的 StreamID**：直通根端口后面的设备时再做。在那之前，SMMU 会按 `C_BAD_STREAMID` 终止这些设备，所以它们仍然是被挡住的（代码里有 `shortcut:` 注释）。
- **event 中断**：用轮询代替。触发条件见 `smmuv3.c` 里的 `shortcut:` 注释。
- **非一致性 SMMU**：直接拒绝，不做缓存维护。
- **CD / Stage 1、ATS、PRI、MSI 直通**：本票都不需要。
- **ARM 的 PCI 枚举、BAR 分配、配置空间模拟**：属于 HV-027/ARM、DM-012/ARM。

## 验证

- **`make host-test`**：新增 `smmuv3_test`，覆盖以下内容：
  - 按 QEMU `smmuv3-internal.h` 的 32 位字段取法读回 STE 的每个字段（abort 与 S2）；
  - 队列指针越过回绕位；忽略溢出位和错误位；
  - event 解码（RnW）和故障类型；
  - ID 寄存器检查（QEMU 的值可用；每缺一项都被拒绝）。
- **新门禁 `test-qemu-smmu`（进 `make test`）**，同一个构建启动两次：
  1. `-M virt,iommu=smmuv3,highmem-ecam=off`，加两台 edu（`dma_mask=0xffffffff`）：
     - VM1 做 RAM → edu → RAM 的拷贝，数据必须到达；
     - VM1 再把拷贝目标设成它自己 `DST_OUT` 的物理地址（`0xC0302000`）。不经翻译的话，这次 DMA 会落进 `DST_OUT`；经过域时，这个 IOVA 没有映射，所以 `DST_OUT` 必须不变，hypervisor 必须打印 `DMA blocked: dev 0x10 (VM1) write 0xc0302000`；
     - VM0 的 edu 没有分配 StreamID。VM0 的 RAM 是恒等映射，所以不经翻译的拷贝会落进它自己的 RAM；这次拷贝必须被默认的 abort 挡住；
     - forbid：`LANDED`、`ARRIVED`、`never completed`、`BUG`、`not assigned`。
  2. 同样的参数，但机器类型是 `virt-9.1`（SMMU 只有 Stage 1）：SMMU 被拒绝，打印 `no stage 2`，VM1 的 StreamID 拿不到，VM1 不启动（forbid `[vm1]`）。
- **既有门禁**：`make test` 的其余场景、`make test-linux`、`make test-x86` 都用默认构建，不含 SMMU，必须照旧通过。
- **变异**：见“结果”。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 通过（exit 0）；`smmuv3 PASS (41 assertions)` |
| `make test`（4 项静态检查 + 35 个 QEMU 场景） | 通过（exit 0）；`test-qemu-smmu` 两次启动都 `ALL PASS`。`pause-fault` 的 `FAIL: service reported quiescence` 是该场景本来就有的反向判据 |
| `make test-linux` | 通过（exit 0，`Linux XVM PASS`），用的是与本分支哈希一致的 initramfs（`LINUX_INITRD=/tmp/initramfs-pre-dm014.cpio.gz`，两个镜像的 sha256 都是 OK） |
| `make test-x86` | 通过（exit 0；`vm_configs.c` 改了，x86 也编译它） |

QEMU 上实测：一次越界写报出两条故障（`0xc0302000` 和 `0xc0302004`），QEMU 把 8 字节的 DMA 拆成两次 4 字节访问。gate 只要求第一条。

变异（每条做完都已恢复）：

| 变异 | 结果 |
|---|---|
| 默认 STE 改成 bypass（`Config` = 0b100） | 被抓到：VM0 的未分配设备 `ARRIVED` |
| attach 不写 STE qword 0 | 被抓到：域内 DMA 丢失，也没有故障行 |
| attach 不发 `CFGI_STE` | **没被抓到**：QEMU 在第一次 DMA 时才读取并缓存 STE，而 attach 发生在 guest 运行之前 |
| STE 去掉 `S2R` | 被抓到：没有故障行 |
| ID 检查去掉 Stage 2 这一项 | QEMU 第二次启动（virt-9.1）被抓到，host 测试也被抓到 |
| 域映射成恒等（gpa → gpa） | 被抓到：VM1 的拷贝写进了 VM0 的 RAM（VM0 报 `ARRIVED`） |
| `vm_arch_create` 忽略 `iommu_assign` 失败 | 被抓到：virt-9.1 那次启动里 VM1 跑起来了（出现 forbid 的 `[vm1]`） |
| 队列判空忽略回绕位 | host 测试抓到 |
| event 的 RnW 取反 | 被抓到：故障行变成 `read` |
| 轮询时不调 `iommu_fault` | 被抓到：没有故障行 |
| 启动时不发 `CFGI_ALL` + `TLBI_NSNH_ALL` | **没被抓到**：QEMU 启动时没有旧缓存 |

### 已知缺口

- **detach / unmap_all 在 QEMU 上没有被执行过**：ARM 没有场景会销毁一个带设备的 VM。这两个函数的顺序由 `iommu_test` 在 host 上覆盖，但 SMMU 命令本身没有被验证。
  触发条件：HV-027/ARM，或者第一个带直通设备的 ARM lifecycle 场景。
- **`CFGI_STE`、启动时的失效命令**：QEMU 上观察不到（见上面两条没被抓到的变异）。在真机上验证，或者等到有 detach 后再 attach 的场景。
  2026-12-28 补：两者现在由 host 的 `smmuv3_order_test` 覆盖；attach 改为写 qword 0 之前也 `CFGI_STE` + `SYNC`，`GBPA` 不应答时拒绝直通，见 [spec](2026-12-28-smmuv3-config-order.md)。
- **真机未验证**：只有 QEMU。屏障（`dsb st` / `dsb ld`）与一致性假设只在 QEMU 上跑过。
- **MSI 被挡住**是按规范推断的，没有测试。
