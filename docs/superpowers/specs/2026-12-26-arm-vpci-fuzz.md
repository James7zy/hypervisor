# ARM：vPCI、vITS 与直通配置的随机测试

日期：2026-12-26　状态：完成　Jira：HV-8

## 问题

`test-qemu-gfuzz` 的剖面里，肇事 VM 没有 vPCI 和 vITS，这两处入口只作为空洞覆盖（该片已知缺口 1）。场景对内存步骤一律接受外部 abort，
“本该成功的模拟访问被错误地拒绝”也看不出来（已知缺口 6）。直通剖面里 Guest 能到达的 EL2 代码更多：ECAM 配置空间过滤、BAR 重映射、
MSI-X 表模拟、MSI 改路由、vITS 命令队列处理。这些代码直接操作真实设备和 SMMU，错误的后果也更重。

## 范围

1. 沿用 gfuzz 的生成器与检查方法，在带直通设备和 vITS 的剖面上随机访问：ECAM（各宽度、各偏移）、BAR 与 MSI-X 表、GITS 寄存器帧、
   由 Guest 内存提供的 ITS 命令（合法、边界、随机），穿插使能与关闭。优先复用 gfuzz.c；分开更清楚就分开，写明理由。
2. 检查：配置空间只读位不变、别的功能不可见、EL2 不 panic、设备的 DMA 与中断不越出本 VM（用 SMMU 事件和旁观 VM 判断）。
3. 已知一定由 EL2 模拟的地址，不再接受外部 abort。
4. 小缺陷在本片修；大的记为已知缺口。

## 验证

QEMU 短版进 `make test`，长版手动。真机：先评估安全性。随机写真实直通设备（RTL8125）的配置空间或 BAR 可能改动固件或 EEPROM，
**默认不在板上对真实设备做随机写**；只跑不触及物理设备的部分（vITS 命令、GITS 寄存器），至多 2 次上电。

## 结果

**QEMU 上没有发现 hypervisor 缺陷，hypervisor 也没有改。**
- pfuzz 跑了 30 个长版种子，共 120 万步；gfuzz 加上新判据后跑了 8 个种子，共 64 万步。全部通过。
- 种下的 12 个 bug 抓到 11 个；另一个 guest 看不到差别（见“种植的 bug”）。
- 这只说明在下文的入口、参数分布和断言范围内没有打出问题。QEMU 与硬件的差别见“QEMU 与硬件的差别”。

本片有一个测试提交：
- 新场景 `test-qemu-pfuzz`（`tests/svm/cases/pfuzz.c`、`tests/svm/expect/pfuzz.txt`、`pfuzz-forbid.txt`、Makefile），已纳入 `make test`；
- gfuzz 的缺口 6 判据。

pfuzz 与 gfuzz 分成两个场景，原因有两个：剖面不同（`svm_smmu`，要直通设备和 vITS），检查方式也不同（每步要读回整个配置头，还有 MSI 检查点）。生成器和失败报告沿用 gfuzz 的做法：固定种子的 xorshift，`-mstrict-align -mgeneral-regs-only`。

### 入口与覆盖

VM1 持有 edu（00:02.0，64 位 MSI、一个向量、没有 MSI-X），配置空间经陷入的 ECAM 访问，BAR0 的 GPA = HPA，DMA 在 SMMU 之后；它还有 vITS。

| EL2 入口 | 已有覆盖 | 本场景 |
|---|---|---|
| ECAM 窗口：`pt_pci.c` `ecam_access` → `pci_vdev_read/write` | host `pt_pci_test`、`pci_vdev_test`；`smmu.c` 的 6 个固定检查 | 1/2/4/8 字节访问，1/8 不对齐；扩展空间；bus 0 的其他功能 |
| 命令寄存器过滤（CMD_PASS、状态 RW1C 丢弃、MEM 0→1 时 restore_bars） | host test_cmd/test_restore | 随机切换 MEM、BME、INTx Disable，中间穿插 BAR 访问 |
| BAR 定址、sizing、不可移动 | host test_bars；`smmu.c` | 写全 1、0 或随机值；MEM 关闭时访问 BAR |
| MSI shadow 与绑定（`msi_write` → `ptdev_msi_set` → `vm_arch_msi_bind` → `gic_its_map`） | host test_msi；`vits_lpi` 场景 | 随机关闭，或打开到 doorbell、打开到别的地址；打开状态下改写 data |
| MSI 重定向（`ptdev_msi_retarget`，由 MOVI/MAPC 触发） | host vits_test | MOVI/MAPC 与真实的物理 LPI 绑定交错进行 |
| vITS 寄存器、命令队列与表（`vits_mmio`、`its_process`、`its_mem`） | host vits_test（20 万步随机，ASan/UBSan）；`smmu.c` its_fuzz 3000 步 | 每步检查寄存器不变式；1/8 的表指向 RAM 之外；ITT 也会指向外面；命令队列在一页内回绕 |
| 物理 ITS（`gic_its.c`） | host gic_its_test | 检查点走一次完整链路：MSI → 物理 LPI → vITS → 虚拟 LPI |
| MSI-X 表陷入、INTx、GICR LPI 寄存器、SMMU | host 测试；`smmu.c` | 不覆盖，见“已知缺口” |

每一步从下列操作中选一种，比例为：配置访问 6/16，BAR 访问 2/16，vITS 写或命令 6/16，MSI 编程 1/16，让 edu 拉中断 1/16。

### 每步检查什么

- **配置空间**：每步都把 0x00..0x4F 读回，检查点读完整的 256 字节，并按 PCI 规则和过滤器的模型比对：
  - ID、头部和能力指针保持不变（写入被丢弃）；
  - 命令寄存器只有 MEM、BME、INTx Disable 跟随 guest，状态的 RW1C 半边被丢弃；
  - BAR0 是放置好的基址，写全 1 后读出 1 MB 掩码；BAR1..5 和 ROM 读 0（第一次读就按规则核对，不是照抄初值）；
  - MSI：Enable 按写入值；MMC/MME 为 0；64 位与设备一致；地址的 bit 1:0 为 0；data 按写入值；
  - 扩展空间、其他功能和 8 字节访问都读全 1。
- **abort**：
  - ECAM 窗口和 ITS 帧上的任何 abort 都判失败，只有不对齐访问允许对齐异常。这就是范围 3。
  - BAR 在 MEM 打开时必须应答（ID 和 liveness 寄存器正确）；MEM 关闭时，允许外部 abort 或读全 1。
- **vITS 寄存器**：
  - CTLR 只有 Enabled 和 Quiescent；IIDR 和 TYPER 保持复位值；
  - CBASER 和 BASERn 在 ITS 打开时忽略写入，关闭时保留地址；
  - CWRITER 按写入值；ITS 打开且队列有效时 CREADR 等于 CWRITER（命令同步执行），并且 32 字节对齐。
- **SMMU**：运行期间不得出现 `[hv] SMMUv3: event`。
- **VM 间隔离**：VM1 读 VM0 设备的 BAR 必须得到外部 abort。
- **中断**：MSI 关着、Bus Master 关着、地址不是 doorbell 或 EventID 不可能有映射时，不许来任何 LPI。只允许 vGIC 的 LPI（8192..16383）或伪中断。edu 的 INTx 线不属于任何 VM，不得出现。
- **MSI 检查点**：每 256 步和结束时各做一次。
  - 像驱动那样重建 vITS 和 MSI，EventID 和 LPI 随机选；
  - edu 的 MSI 必须作为这个 LPI，在选定的 vCPU 上恰好到达一次，不能有别的中断；vCPU 随机选，一半的检查点在 MSI 使能之后再把事件移到另一个 vCPU。
  - 这一步验证的是随机状态之后绑定还能往返。
- **旁观者 VM0**（在自己的 pCPU 上）：
  - 自己的 edu（00:03.0）的 BAR、命令寄存器和 liveness 保持不变；
  - 384 KB 内存保持图案。这段内存的物理地址等于 VM1 交给 vITS 的 GPA：vITS 如果把 GPA 当作 PA 去写，就会写到这里。
  - 1 ms vtimer 正常，离开 pCPU 不超过 1 s。
  - 运行到 VM1 的 vCPU1 下线为止，`PFUZZ_SECS` 是上限。
- **结束时**：PSCI_VERSION 和 HC_VERSION 仍有应答。
- **失败报告**：打印 seed、step、地址、实得值、期望值、ESR、FAR。

### 运行与复现

短版：seed 1，2000 步，`SVM_TEST_TIMEOUT` 默认 30 s，场景本身约 0.6 s。长版或复现：

```sh
make test-qemu-pfuzz PFUZZ_SEED=7 PFUZZ_STEPS=40000 PFUZZ_SECS=200 SVM_TEST_TIMEOUT=240
```

参数写进 `build/test-pfuzz/pfuzz/.args`，参数一变就重编两个 guest。用失败行里的 seed，同一种子可以精确重放。

### 结果数据（D，单 slot）

| 运行 | 结果 |
|---|---|
| pfuzz 短版 | ALL PASS |
| pfuzz 长版，seed 101..130，每个种子 40000 步，16–19 s | 30/30 PASS：<br>• 224240 条命令，16164 次表在 RAM 之外；<br>• 28835 次不对齐访问，全部读全 1，没有对齐异常；<br>• 38447 次在 MEM 关闭时访问 BAR，全部读全 1，没有 SEA；<br>• 旁观者 0 次错读，最长离开 7 ms |
| gfuzz 短版（a76、a72）和长版 seed 301..308（每个 vCPU 40000 步） | 全部 ALL PASS |
| `make test` | rc=0 |

这些运行都在 rebase 之前完成，基于 998d3190，hypervisor 还没有 vITS 表属性的修复。评审后场景又加了几项检查（最终提交 a190be77，基于 864f7313），最终结果见“门禁与上板”。

### 种植的 bug

草稿工作树已删除。以下都是 seed 1 的短版。

| 改动 | 抓到的位置 |
|---|---|
| CMD_PASS 多放行 I/O Space 位 | step 573，0x04 读到 0x100405 |
| 0x3C Interrupt Line 写透到设备 | step 1251 |
| MSI 地址的低 2 位不清 | step 21 |
| VM1 能读 00:03.0（VM0 的功能） | step 24，读到 0，应为全 1 |
| ITS 打开时 CBASER 仍可写 | step 10 |
| 命令越过队列时 CREADR 不跟上 CWRITER | step 272 |
| vITS 写表时把 GPA 当 PA | 检查点 0：MSI 没到，旁观者发现 804 次错读 |
| 直通 MSI 的 EventID 被改（data ^ 1） | 检查点 0 |
| ECAM 的 1 字节读注入 SEA | step 51，`an emulated register took an abort` |
| vUART 0x100..0xFDF 的读被拒（针对 gfuzz 缺口 6） | gfuzz step 36 |
| guest 关掉 MSI 后设备仍开着、绑定保留 | seed 1 的 step 1304；seed 2、3 在 2000 步内没碰上 |
| 事件移动后跳过物理 LPI 的改投 | **没抓到**（3 个种子） |

改投只决定 EL2 在哪个 pCPU 上收到物理 LPI；到达之后才翻译并投给正确的 vCPU（必要时跨 pCPU kick），所以 guest 看不到差别。

“GPA 当 PA”起初是读写一起改错，结果只有 VM1 失败，旁观者没看到变化：命令本身也从 VM0 的内存读出，读到的是图案，全是无效命令，什么都没写。改成只在写路径上出错后，旁观者才发现错读。所以旁观者只能看到写错位置的情况。
最后一个 bug 在旧的 gfuzz 判据下会被当成普通的 SEA 计数而通过（按代码推断，没有在旧版上实测）。

### QEMU 与硬件的差别

- **不对齐访问**：QEMU 9.2.4 上，EL1 关着 MMU 对 Device 内存做不对齐访问时，不产生对齐异常，而是直接陷入 EL2，ECAM 按空槽回全 1（场景检查了这一点）。按架构，真机要产生对齐异常，这条路径在板上可能根本到不了 EL2。
- **MEM 关闭时访问 BAR**：QEMU 返回全 1，不报 abort；真机可能报外部 abort。判据两种都接受。
- **cache**：QEMU 不模拟 cache。gfuzz 在板上发现的那类属性问题，这里看不到。

### 为什么不上板

- vITS 只给持有 `pt_bdf` 的静态 VM（或 DM 拉起的 VM）。板上唯一的 PCIe 功能是 RTL8125，要有 vITS，就得把它直通给 VM1，SMMU STE、BAR 映射和配置过滤都会落到真设备上。
- §验证默认禁止在板上随机写真设备的配置空间和 BAR。
- 检查点需要设备真的发出 MSI，而 RTL8125 没有 edu 那样的“拉中断”寄存器。
- vITS 的代码与板子无关，host 上已有 20 万步的随机测试覆盖。

值得上板的是 gfuzz 的缺口 6 判据。它只涉及纯模拟的 vGIC 和 vUART 窗口，RK3588 的构建已经编过。上板结果见“门禁与上板”。

如果以后要在板上跑 vITS 部分，需要一个“只分配、不碰设备”的新剖面：`pt_bdf` 指向 RTL8125，场景跳过配置、BAR 和检查点的 MSI。这不在本片范围内。

### 门禁与上板

- QEMU（D）：`make test` ×2（rc=0，各 61 行 `ALL PASS`）、`make test-linux`、pfuzz 长版种子 211..220（10/10）、短版 15 次（其中 10 次另一个 slot 有负载）、
  gfuzz 短版两种 CPU，全部通过。第二次 `make test` 与长版跑的是最终提交。
- hypervisor、DM 与 dtb 的二进制与 develop 相同。
- RK3588（1 次上电）：gfuzz 带新判据。
  1. 对照：还没有取指修复的 hypervisor（42786627），种子 401、403、404 **3/3 失败**，都是“模拟的访问得到外部 abort”，而且更早：401 从第 56 步提前到第 47 步，
     403 在旧判据下曾经通过。证实了 gfuzz 缺口 6 里的推测：读到旧字的解码多半表现为一次外部 abort。
  2. 当前 hypervisor：种子 401..420，**20/20 通过**。
  3. Linux 回归通过。
- 评审：PASS，读过的 vPCI 与 vITS 代码里没有发现缺陷；建议的检查已并入场景。
- 短版会跑满 30 s（QEMU 不会自己退出），`make test` 因此多 30 s。

## 已知缺口

1. 场景够不到 MSI-X 表的陷入：edu 只有 MSI。要覆盖，需要换一个 QEMU 里带 MSI-X 的设备（igb、e1000e、nvme），再加一个剖面变体。逻辑已由 host 测试覆盖。
2. 不做 DMA（edu 每次传输 100 ms）。SMMU 只由 `smmu.c` 覆盖。
3. PROPBASER 不随机：LPI 配置表固定为全部使能。
4. INTx 只间接覆盖：静态 VM 拿不到 INTx 线，运行时分配 INTx 的路径只有 host test_intx 覆盖。
5. vITS 不实现 MOVALL（跳过并计数），场景不发这条命令。
6. 断言只能发现 PCI/GIC 规则和本工程设计语义下可见的结果。EL2 内部不反映到这些结果上的破坏，发现不了。
