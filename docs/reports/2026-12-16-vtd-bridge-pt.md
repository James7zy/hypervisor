# VT-d：直通 PCIe root port 后面的功能（Intel 列）：切片报告

> 日期：2026-12-16。关联：HV-064（Jira HV-276）的 Intel 列，接 [AMD 列](2026-12-16-amd-bridge-pt.md)。设计见 [spec](../superpowers/specs/2026-12-16-vtd-bridge-pt.md)。

## 为什么要做

- AMD 列做好的 x86 桥后直通与 IOMMU 无关：上游与隔离组检查、vBDF、按主机 BDF 绑 MSI、bus ≠ 0 只用 MSI，VT-d 与 AMD-Vi 共用。但 `test-x86-dm` 的 root port 一轮只在 svm 上跑，VT-d 一侧没有验证过。
- VT-d 的 DMAR device scope 只接受一跳路径（`vtd_tbl.c` 的 shortcut）。QEMU 只会写一跳，真实板子的 DMAR 却会给出多跳路径。
- RED 审计的结论（全部由 vmx 的 root port 一轮验证）：
    - **根端口后的功能在 VT-d 上不用改代码**。QEMU 9.2 的 DRHD 不置 INCLUDE_PCI_ALL，为每个根总线功能写一跳 scope，root port 0:8.0 写成 type 2（桥）。`vtd_drhd_covers` 读桥的 secondary/subordinate，把 bus 1 也算进覆盖范围；`pci_scan` 在 `x86_iommu_init` 之前（`cpu.c:140-142`），读到的是固件编好的总线号。
    - context 表、IRTE（SVT=01、SQ=00、SID = 主机 BDF）和 fault 的 SID 都按实时的主机 BDF。
    - QEMU 的 `intel_iommu` 按 (`PCIBus*`, devfn) 建地址空间，总线号每次现读，没有 AMD-Vi 那个[过时总线号](../debug/2026-12-16-qemu-amdvi-stale-bus-num.md)的问题。

## 改了什么

| commit | 内容 |
|---|---|
| `006adf9b` | `vtd_dmar_parse(dmar, d, cfg_read_fn)` 按 VT-d 8.3.1 解析多跳 device scope；去掉一跳的 shortcut；`vtd.c` 传 `pci_cfg_read`；`vtd_test` 跟着换签名。4 个文件，+81/-32。 |
| `fa80e9e9` | `vtd_test` 加两跳、三跳、跳过与拒绝的用例（69 条断言）；`test-x86-dm` 的 root port 一轮 vmx 也跑，断言 VT-d fault 的 dev 0x100、没有 dev 0x100 的中断拦截、IRTE 校验 1:0.0。2 个文件，+109/-56。 |

### 设计

- **逐跳解析**：路径从 scope 的 start bus 开始，最后一跳之前的每一跳都必须是 PCI-to-PCI 桥（header type & 0x7F == 1），且 secondary bus 非 0，它就是下一跳的总线；最后一跳给出设备号和功能号。读配置空间用的 `cfg_read_fn` 与 `vtd_drhd_covers` 相同，host 测试可以替换它。
- **解析不了时**：
    - **功能或桥的 scope 跳过**，打印 `[hv] VT-d: DMAR scope from bus … left out: … is not a numbered bridge`。真实 DMAR 会列出不存在或被禁用的 root port，拒绝整张表会让这类板子整个关掉 VT-d。跳过是安全的：这个 scope 不覆盖任何功能，而 `uncovered()` 仍会在单元缺了一个在场功能时拒绝它。
    - **I/O APIC 的 scope 拒绝整张表**：I/O APIC 一定在场，跳过会让 IRTE 的 SID 校验指向错误的设备（第 1 轮审查的 minor）。
    - **长度畸形**（半跳、零跳）拒绝整张表。

```mermaid
sequenceDiagram
    participant C as cpu.c
    participant P as pci_scan
    participant V as vtd.c x86_iommu_init
    participant T as vtd_tbl.c vtd_dmar_parse
    participant H as 主机配置空间
    C->>P: 扫描（固件已给桥编号）
    C->>V: x86_iommu_init
    V->>T: vtd_dmar_parse(dmar, d, pci_cfg_read)
    loop 每个 device scope
        loop 最后一跳之前的每一跳
            T->>H: 读 (bus, dev, fn) 的 header type 与 secondary bus
            H-->>T: 是已编号的桥：secondary bus 成为下一跳的总线
        end
        alt 路径解析成功
            T->>T: 终点 BDF 记入 scope 或 ioapic_sid
        else 功能 / 桥 scope 解析不了
            T->>T: 打印 left out，跳过
        else I/O APIC scope 解析不了，或长度畸形
            T-->>V: -1，不启用 VT-d
        end
    end
    V->>V: uncovered()：在场的功能都要被覆盖
```

### 设计模式

- 不新增结构：沿用 `vtd_drhd_covers` 已有的“注入配置读函数”做法（策略以函数指针传入），host 测试用假的配置空间驱动多跳路径。

## 验证

- **host 测试**：`vtd` 59 → 69 条断言，覆盖：
    - 两跳与三跳路径；
    - 经过非桥功能、端点、未编号桥时跳过并打印 `left out`；
    - I/O APIC 的路径解析不了 → -1；
    - 半跳、零跳 → -1。
- **RED** `3bdd5ac5`。变异：RED 的 7/7，审查的 10/10，第 2 轮的 4/4 都被抓到（这些数字来自审查，日志里没有）。
- **第 1 轮门禁**（feat `f6c2925d`、test `45a811ab`，gate 日志目录 `hv-artifacts/rk3588-gates/vtdbridge/` 顶层）：

```
head 45a811ab make X86=vmx test-x86-dm #1 rc=0 time=125s [D-ok on-D-s0]
head 45a811ab make X86=vmx test-x86-dm #2 rc=0 time=111s [D-ok on-D-s0]
head 45a811ab make X86=vmx test-x86-dm #3 rc=0 time=109s [D-ok on-D-s0]
head 45a811ab make test-x86-dm (svm) rc=0 time=193s [D-ok on-D-s0]
head 45a811ab make test-x86-linux (svm) rc=2 time=24s [D-ok on-D-s0]
```

- vmx 三次都有 root port 一轮。`test-x86-linux`（svm）失败在 VM0 的 IPI 检查：`AssertionError: ((33, 21), (34, 65), 0)`，CPU1 的 RES 只涨了 44，`IPI_MIN` 是 45，循环用时 0 s（没有慢）。
- 本片只改 VT-d 代码，svm 不走 VT-d。前几片 VM0 的同一个数是 51–56（x86rtc、x86net-b、x86vhost、x86bridge 的 svm 与 vmx）。第 2 轮重跑：svm 52 / 52，vmx 59 / 52（VM0 / VM1）。
- 记为观察到的一次偶发，阈值不变；再出现时去看 CPU1 的空闲路径。

### 关卡② 证据

日志在 gate 日志目录的 `r2/`。候选 `fa80e9e9`，先补跑验收的 3 项，再跑关卡② 的 8 项，共 11 项，全部 rc=0：

```
head fa80e9e9 make test-x86-linux (svm) rc=0 time=276s [D-ok on-D-s0]
head fa80e9e9 make X86=vmx test-x86-linux rc=0 time=100s [D-ok on-D-s0]
head fa80e9e9 make X86=vmx test-x86-dm rc=0 time=103s [D-ok on-D-s0]
head fa80e9e9 make test-linux rc=0 time=351s [D-ok on-D-s0]
head fa80e9e9 make host-test rc=0 time=7s [local NOT-ON-D]
head fa80e9e9 make test rc=0 time=804s [D-ok on-D-s0]
head fa80e9e9 make test-x86 (svm) rc=0 time=111s [D-ok on-D-s0]
head fa80e9e9 make X86=vmx test-x86 rc=0 time=113s [D-ok on-D-s0]
head fa80e9e9 rk3588 build rc=0 time=5s [local NOT-ON-D]
head fa80e9e9 make test-x86-dm (svm) rc=0 time=194s [D-ok on-D-s0]
head fa80e9e9 make X86=vmx test-x86-dm rc=0 time=102s [D-ok on-D-s0]
```

vmx 的 root port 一轮（`r2/adm-vmx.log`）：

```
behind a root port: real-time VM2 --pt 0x100 (edu at 1:0.0, port 0:8.0), /init in 4 s; seen at 0:8.0 (lspci), BAR0 0xfe600000 (GPA = HPA); DMA through its RAM ok, 0x41000000 blocked (VT-d fault, dev 0x100), 4 MSIs remapped through VT-d IRTEs checked against 1:0.0; INTx refused, MSI only; quiesced at the destroy
```

- `r2/vmxdm.log` 同样（`/init` 3 s）；svm 一轮与 AMD 列相同。
- 两轮所有日志里都没有 `left out`：QEMU 的 DMAR 只有一跳路径，全部解析成功。
- `test-x86-linux` 的计数：svm `io_req 2323 / hsm 2462`，与上一片相同；vmx `2306 / 2444`，上一片是 `2307 / 2446`（x86rtc 那片也是 `2306 / 2444`，在以前出现过的范围内）。

### gate 镜像

不变：两个 sha256 pin 都没有改，DM 仍是 `7e1f3df5`。

## 独立审查

- **第 1 轮 PASS**，2 个 minor，都在第 2 轮修掉：
    - 解析不了的 I/O APIC scope 也被跳过 → 改为拒绝整张表；
    - 跳过 scope 不留日志 → 打印 `left out`。
- **第 2 轮 delta 审查 PASS**：两个 minor 都已修好。
    - 解析不了的 I/O APIC scope 返回 -1；
    - 跳过时打印 `left out`，host 测试经一个基于 vsnprintf 的 printk 桩核对整行文字；
    - 没有越界读：循环停在第一个失败的那一跳。
    - `vtd_tbl.c` 的 printk 在 `x86_iommu_init` 里执行，那里本来就会打日志，所以在这里打印没有问题。
    - 1 个 nit 接受为已知缺口、不修：所有“停下”的用例都停在 bus 0，所以日志行里总线号打错的变异能存活。只影响日志文字，不影响覆盖与隔离。

## 墙钟

- 15:55 开始（上一片的文档提交 `3f395871` 之后）。
- 16:02 RED，16:04 第 1 轮提交，16:15 第 1 轮门禁停在 IPI 检查。
- 16:16 第 2 轮，16:52 关卡② 的 `sum` 写完。之后是本文档。

## 已知缺口

- **多跳路径只有 host 测试**：QEMU 的 DMAR 不会给出多跳路径，gate 覆盖不到。
- ~~**交换机后面的功能在 x86 上仍一律拒绝**：x86 读不到 ACS（没有 ECAM），见 [AMD 列](2026-12-16-amd-bridge-pt.md)。~~ 已解决，见 [ECAM 报告](2026-12-16-x86-ecam.md)：每个下行端口都有 ACS 时可以直通（只有 host 测试）。
- **真实 Intel 硬件没有验证**（HV-275）。
- **只支持一个 DRHD**，与 [HV-028/Intel spec](../superpowers/specs/2026-12-04-hv028-intel-design.md) 相同。
- **`left out` 日志里的总线号没有被测到**（delta 审查的 nit）：停下的用例都在 bus 0。只影响日志文字。
- **IPI 检查的偶发失败**：只出现过一次（44 < 45），没有查根因。
