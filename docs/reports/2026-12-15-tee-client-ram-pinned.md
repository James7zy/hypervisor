# 运行中的 OP-TEE 客户端，RAM 映射不许撤也不许改：切片报告

> 日期：2026-12-15。OP-TEE 中介层（Jira HV-34，ARM，QEMU）。补 [DM TEE 客户端报告](2026-12-15-dm-tee-client.md)的已知缺口“客户端期间不得 UNSET_MEMSEG 它的 RAM”。设计见 [spec](../superpowers/specs/2026-12-15-tee-client-ram-pinned.md)。

## 为什么要做

- OP-TEE 会一直持有客户端共享内存的物理地址，直到 `VM_DESTROYED`。这期间如果 Service VM 用 `HC_VM_MEM_REGION` 把客户端的 RAM 撤掉或换成别的页，原来的页可能被 Service VM 的内核回收另用，OP-TEE 之后再写就会破坏别人的内存。
- 今天 DM 只在 ivshmem BAR 移动时做运行期 UNMAP，那些页本来就共享且有后备，没有实际暴露。但 hypervisor 没有强制这一点，只靠 DM 的约定。
- 审查又发现中介层收地址的范围比 RAM 宽：`optee_ram_pa` 接受任何可写 Normal-WB 的 Stage-2 叶子，包括 MMIO 窗口里的 ivshmem BAR2，以及 ADR-0036 的 peer 窗口（VM0 里映射的 VM1 RAM）。

## 改了什么

| commit | 内容 |
|---|---|
| `5dcbcd09` | hypervisor：`mem_region_locked` 对 STARTED 的 OP-TEE 客户端（`config->tee`），与其 RAM 窗口重叠的 MAP / UNMAP / PROTECT 回 `HC_EBUSY`；`overlaps()` 防回绕；`hypercall.h` 记下这种 EBUSY。arm64 `optee_ram_pa` 先要求 IPA 在该 VM 的 RAM 窗口里，再查 Stage-2。3 个文件，+26/-2。 |
| `5c0da09e` | host 测试：`hypercall_test` 加 `test_mem_region_tee`，408 → 450 条断言。1 个文件，+107。 |

### 设计

- **RAM 用已有的窗口**：`vm_config.mem_base/mem_size`，就是 ADR-0038 已经用来限制 post-launched MAP 的那个窗口。ivshmem 的 BAR 在 PCI MMIO 窗口里，和 RAM 分得开。
- **客户端用 `config->tee` 判断**：它是 common 状态，只有登记成功才为真，撤销 TEE 或重新 create 时清掉。
- **只拦 STARTED（含暂停、静默）**：OP-TEE 只能从 guest 自己的调用里得到物理地址，登记后还没运行过的 VM 不持有任何物理地址。CREATED 就是这种情况，包括复位之后（复位先发 `VM_DESTROYED` 再重新登记）。所以 DM 启动时的 RAM MAP 和 HSM `SET_MEMSEG` 失败时的回滚都照常可用。
- **三种 op 一律拒**：UNMAP、覆盖 RAM 的 MAP、PROTECT。不遍历页表；PROTECT 本身不威胁 OP-TEE 持有的物理地址，一并拒绝只是为了简单，今天也没有人发。
- **退一步方案不可行**（spec 的 RED 审计）：“登记期间拒绝所有 MEM_REGION”会挡住 DM 在登记之后做的 RAM MAP，也会挡住 ivshmem `bar2_sync` 运行中的 BAR2 UNMAP / MAP。
- **中介层同一个范围**：`optee_ram_pa` 先检查 `ipa - mem_base < mem_size`，不在窗口内回 -1，中介层按翻译失败拒绝这次调用；在窗口内才走原来的 `stage2_ram_gpa2hpa`。这样中介层认的 RAM 和守卫保护的 RAM 是同一个范围；ivshmem BAR2 与 peer 窗口不再能作为 OP-TEE 共享内存的来源。合法来源都在窗口内：VM0 的 `0x40000000` 起 768 MB、VM1 的 256 MB、DM MAP 给 VM2 的 RAM、SVM guest 的 2 MB。
- **不改 ABI、HSM、DM**：EBUSY 是已有、有文档的“现在不行”。gate 镜像不用换。

```mermaid
sequenceDiagram
    participant DM as DM / HSM
    participant HC as hypercall.c mem_region_locked
    participant S2 as vm_arch_mem_region / IOMMU
    participant G as VM2（OP-TEE 客户端）
    participant M as arm64 optee_ram_pa
    participant T as OP-TEE
    DM->>HC: VM_SET_AFFINITY 带 TEE（VM2 为 CREATED）
    Note over HC: config->tee = 1
    DM->>HC: MEM_REGION MAP RAM（CREATED，放行）
    HC->>S2: 建 Stage-2 与 IOMMU 映射
    DM->>HC: VM_START
    G->>M: CALL_WITH_ARG，共享内存的 IPA
    M->>M: IPA 在 [mem_base, mem_base+mem_size) 内？
    M->>T: 在窗口内：翻成 PA 交给 OP-TEE
    Note over M: 窗口外（BAR2、peer 窗口）：翻译失败，调用被拒
    DM->>HC: MEM_REGION UNMAP RAM 的一页（STARTED，已暂停）
    HC-->>DM: HC_EBUSY，表和 IOMMU 都不动
    DM->>HC: MEM_REGION UNMAP / MAP ivshmem BAR2（MMIO 窗口）
    HC->>S2: 照常执行
    DM->>HC: VM_DESTROY
    Note over T: VM_DESTROYED，OP-TEE 放下这些 PA，之后的 MEM_REGION 不再受限
```

### 设计模式

- 不新增结构：在 `HC_VM_MEM_REGION` 已有的前置检查（状态、调用方）里多加一个守卫条件；中介层在已有的地址翻译回调里多加一个范围检查。

## 验证

- **host 测试**（`5c0da09e`，`hypercall_test` 450 条断言）：
    - 客户端 STARTED、已暂停且静默时：RAM 窗口内的 UNMAP、跨过窗口第一页的 UNMAP、覆盖 RAM 的 MAP、改成只读的 PROTECT 都回 `HC_EBUSY`，表和 IOMMU 都没有被调用；窗口最后一页的 UNMAP、从高地址回绕到窗口上的 UNMAP 同样被拒；恰好结束在窗口起点、恰好从窗口末尾开始的 UNMAP 照常通过。
    - 同一 VM 的 PCI MMIO 窗口（ivshmem BAR）MAP / UNMAP 照常。
    - CREATED 时 RAM 的 MAP / UNMAP 照常：首次运行之前（DM 设好亲和后才 MAP RAM），以及复位之后。
    - 不再是客户端之后（清 TEE 标志，或 destroy 再 create），所有 op 照常。
    - `make host-test` 共 95 行 PASS。
- **RED**：RED 提交 `970272de` 在 develop `a937669f` 上（`hv-artifacts/teeram/red-all.txt`），444 条断言，7 条失败：

```
FAIL tests/host/hypercall_test.c:1507: hypercall_dispatch(service, HC_VM_MEM_REGION, ram_unmap, &ret) == HC_EBUSY
FAIL tests/host/hypercall_test.c:1508: hypercall_dispatch(service, HC_VM_MEM_REGION, edge_unmap, &ret) == HC_EBUSY
FAIL tests/host/hypercall_test.c:1509: hypercall_dispatch(service, HC_VM_MEM_REGION, ram_over, &ret) == HC_EBUSY
FAIL tests/host/hypercall_test.c:1510: hypercall_dispatch(service, HC_VM_MEM_REGION, ram_ro, &ret) == HC_EBUSY
FAIL tests/host/hypercall_test.c:1511: mem_log_n == 0 && iommu_call == 0
FAIL tests/host/hypercall_test.c:1515: mem_log_n == 2 && iommu_call == 'u' && iommu_ipa == 0x10100000ULL
FAIL tests/host/hypercall_test.c:1539: hypercall_dispatch(service, HC_VM_MEM_REGION, ram_unmap, &ret) == HC_EBUSY
hypercall FAIL (444 assertions)
```

- **变异**：第 1 轮审查时 5 个改坏 `overlaps()` 的变体没被测到；第 2 轮加的 6 条边界断言（在第 1 轮的 feat 上本来就通过）之后，审查者报告 5 个全被测到。`hv-artifacts/teeram/red2.txt` 留有其中两个的输出：
    - 变体 A（`ipa` 落在 `[base, base+size]`，末端差一、不防回绕）：3 条失败；
    - 变体 B（只看起点是否在窗口内、不防回绕）：6 条失败。
- **中介层的窗口限定没有直接测试**：`vmexit.c` 有内联汇编和 arch 头文件，host 测不了；QEMU 里也没有 case 把窗口外已映射的页交给 OP-TEE。只靠下面 5 个 OP-TEE case 证明它不误伤。（2026-12-15 已补拒绝路径的 QEMU 探针，见[窗口外探针报告](2026-12-15-tee-probe-outside-ram.md)。）
- **OP-TEE QEMU 环境**（TF-A + OP-TEE，NS-virtualization；脚本在仓库外，`optee.sum`），候选 `5c0da09e`，5 个 case 全部 rc=0：

```
head 5c0da09e optee tee rc=0 time=99s
head 5c0da09e optee tee_clients rc=0 time=99s
head 5c0da09e optee xtest2 flash-g2.bin rc=0 time=250s
head 5c0da09e optee dm_tee flash-g2.bin rc=0 time=43s
head 5c0da09e optee dm_tee_full rc=0 time=14s
```

  - `tee`：8 个 `EBADADDR` 探针全部照旧（RAM 窗口外、跨页、页表指向设备等）。
  - `xtest2`：两个 VM 都是 138 个用例 0 失败（VM0 39026、VM1 39021 个子测试，0 失败）；日志里没有 `0xb200000f` 的拒绝（基线里有，`eb0bbeea` 之后已消失）。
  - `dm_tee`：VM2 的 `Added guest 3` / `Removing guest 3` 顺序仍恰好是 `ARARARARARAR`。
- **QEMU 不加新 want**：要驱动一次被拒的 UNMAP，得先暂停 VM2、改 `hsm_test`、重建镜像，还会和 DM 自己的 pause 抢；守卫由 host 测试覆盖。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/teeram/`（`sum`、各项 `*.log`，OP-TEE 五个 case 在 `optee-*.log`，镜像校验在 `pins.log`）。候选 `5c0da09e`，8 项全部 rc=0：

```
head 5c0da09e make test-linux rc=0 time=347s
head 5c0da09e make host-test rc=0 time=7s
head 5c0da09e make test rc=0 time=798s
head 5c0da09e make test-x86 (svm) rc=0 time=110s
head 5c0da09e make X86=vmx test-x86 rc=0 time=112s
head 5c0da09e rk3588 build rc=0 time=5s
head 5c0da09e make test-x86-dm (svm) rc=0 time=101s
head 5c0da09e make X86=vmx test-x86-dm rc=0 time=57s
```

- **ivshmem BAR 移动照常**：`ivshmem maps 17 unmaps 16 trapped 0 msix sent 10 refused 3`，与上一片相同。BAR2 在 MMIO 窗口里，守卫不碰它。
- **第 1 轮的门禁中止了**：在 `5da7a8da`（第 1 轮的 test）上开跑后，审查要求补中介层限定和边界断言，门禁中止（`aborted-5da7a8da/sum`：`aborted: review fix pending`）；中止前 `dm_tee`（67s）与 `dm_tee_full`（17s）已通过。正式证据全部来自 `5c0da09e`。
- **计数**（`test-linux` 日志，各一次运行，`teenoroom` = `83122746`）：

| 计数 | teenoroom | 本片 |
|---|---|---|
| VM1 DM io_req | 60 | 58 |
| VM2 DM io_req / hsm 合计 | 1858 / 2123 | 1852 / 2121 |
| VM2 console 中断 | 1 | 1 |
| blk：kick / 注入中断 / guest 中断 / 写 | 126 / 112 / 82 / 27 | 130 / 110 / 80 / 24 |
| net：kick / 注入中断 | 9 / 16 | 9 / 16 |
| rng / i2c / gpio 中断 | 130 / 7 / 26 | 130 / 7 / 26 |
| vhost-net / vhost-vsock 中断 | 13 / 17 | 13 / 16 |

  - 只有抖动：本片没有改 virtio 路径，数据检查全部通过。

### gate 镜像

- 没有变化：本片不改 DM、HSM，两份 gate 镜像与 OP-TEE 环境的 initramfs-dmtee 都没有重建，也没有重新 pin（`pins.log` 校验全部 OK）。

## 独立审查

两轮，都是 PASS：

- **第 1 轮**，带 4 个 minor：
    - **minor 1**：中介层也要限定在 RAM 窗口（`optee_ram_pa` 原来收 BAR2）。第 2 轮的 feat 完成，顺带堵上了 peer 窗口。
    - **minor 2**：spec 要写明不覆盖静态客户端的理由。spec 的“不做”一节已写：静态客户端只在测试配置 `linux_tee_clients` 里有，Service VM 的 DM 从不对它们发 MEM_REGION。
    - **minor 3**：补边界测试（最后一页、贴着窗口两侧、回绕）。第 2 轮的 test 加了 6 条。
    - **minor 4**：host 测试里的 destroy 是假的（直接把槽位置成 EMPTY 再 create），接受。
- **第 2 轮**：5 个原先存活的 `overlaps()` 变体全被测到。接受的缺口：中介层限定没有 host 或 QEMU 测试，建议以后加一个 SVM `tee` 探针，把一个已映射的设备页或 peer 页交给 OP-TEE。

## 流程

- **subagent 分派**：RED 测试专家、开发者、关卡②门禁、审查、文档（本文档）。

## 墙钟

- 07:10 上一片文档提交 `a937669f` 之后开始：
    - 07:17 RED 提交（`970272de`）；
    - 07:19 第 1 轮 GREEN（`6b1fbb76`）与 test（`5da7a8da`），门禁随即开跑，07:24 为审查修正中止；
    - 07:27–07:28 第 2 轮：test 加边界断言，feat 加中介层限定，得到 `5dcbcd09` / `5c0da09e`；
    - OP-TEE 五个 case 约 07:30 到 07:38，关卡② 约 07:38 到 08:04；
    - 本文档约 08:10。总共约 1 小时，在 spec 的半天时间盒内。

## 已知缺口

- ~~**中介层的窗口限定没有直接测试**（审查第 2 轮接受）：没有 case 把窗口外已映射的页（ivshmem BAR2、peer 窗口）交给 OP-TEE；建议以后加 SVM `tee` 探针。~~ 已解决：SVM `tee` case 把 VM0 自己的 io_req 页（已映射、RW Normal-WB、在 RAM 窗口外）交给中介层，撤掉限定时两个探针都失败，见[窗口外探针报告](2026-12-15-tee-probe-outside-ram.md)。BAR2 与 peer 窗口本身仍没有探针，它们走的是同一条限定。
- **静态 TEE 客户端不在守卫内**：`vm_configs` 的 `arch.tee_client` 只在测试配置里出现，Service VM 的 DM 不对它们发 MEM_REGION。
- **过度拒绝**：复位后重新登记若因没有空位失败，`config->tee` 仍为真，守卫会一直拒到 destroy。这是安全的方向，接受。
- **只防撤页，不跟踪 OP-TEE 实际持有哪些页**：整个 RAM 窗口一起锁住，精确跟踪（REGISTER_SHM 等）超出中介层现有状态。
- **RK3588 没有验证**：板上没有刷 OP-TEE（由用户决定）。
