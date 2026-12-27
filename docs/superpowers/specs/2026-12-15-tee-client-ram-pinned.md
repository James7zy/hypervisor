# TEE 客户端登记期间，拒绝解除或改动它的 RAM 映射

日期：2026-12-15｜Jira：HV-34（ARM，QEMU）｜时间盒：半天（到期没定型就停，记成缺口）

## 为什么

[DM TEE 客户端报告](../../reports/2026-12-15-dm-tee-client.md) 记下的已知缺口：**客户端期间不得 UNSET_MEMSEG 它的 RAM**。

- OP-TEE 会一直持有客户端共享内存的物理地址，直到 `VM_DESTROYED`。
- 如果 Service VM 在这期间对该 VM 的 RAM 发 `HC_VM_MEM_REGION` UNMAP，或者重新 MAP 到别处，原来那些页就可能被 Service VM 的内核回收、另作他用。之后 OP-TEE 往这些物理地址写，就会破坏别人的内存。这是跨域的完整性问题。
- 今天的 DM 只在 ivshmem BAR 移动时做运行时 UNMAP。那些页仍然共享，也有后备，所以没有实际暴露。但 hypervisor 并没有强制这一点，只是靠 DM 的行为约定。

## 做（候选，RED 审计后定）

在 `hc_vm_mem_region` 里加一个条件：目标 VM 是登记了的 TEE 客户端（中介层的 `clients[]`，或者 `vm_tee_client()` 加上已登记）时，凡是会撤掉或替换它 **RAM** 页的 op 都拒绝，回 `HC_EBUSY`：
- UNMAP；
- MAP 覆盖已经映射的 RAM；
- 降低权限的 PROTECT。

**关键是定义"RAM"**，RED 要审计 hypervisor 能否认出客户端的 RAM 范围：
- 首选已有的数据，例如 `vm_config` 的内存布局，或者 DM 建 VM 时 MAP 的、以 `ctx->ram` 为源的范围记录；
- 如果做不到，退一步：客户端登记期间，对它的所有 MEM_REGION 写操作一律拒绝。代价是 ivshmem BAR 不能移动，需要核实 DM 的 ivshmem 是否会在 VM 运行中移动 BAR；
- 两个都不行，就停下，把缺口留着，写明原因。

## 不做

- 精确跟踪 OP-TEE 持有哪些页（REGISTER_SHM 等），这超出了中介层现有的状态。
- 静态 TEE 客户端（vm_configs 的 `arch.tee_client`）：守卫不覆盖它们。MEM_REGION 其实也接受静态目标；不做的理由是，今天只有测试配置（linux_tee_clients）里才有静态客户端，而且 Service VM 的 DM 从来不对它们发 MEM_REGION。
  2026-12-26 补：这条不做留下了一个洞：Service VM 可以先把自己的页 MAP 进复位后的静态客户端，等它登记给 OP-TEE 后再收回。守卫已改用 `vm_tee_client`，覆盖所有客户端，见[OP-TEE 中介层随机测试](2026-12-26-optee-med-fuzz.md)。

## 验收

1. **host 测试（RED 先写）**：
    - 客户端：对 RAM 的 UNMAP、覆盖 MAP、降权 PROTECT 都返回 HC_EBUSY，表不变。
    - 撤销 TEE（`vm_arch_tee` off）或者 VM_DESTROYED 之后，可以再做。
    - 非客户端行为不变。
    - ivshmem BAR 窗口（不是 RAM）的操作照旧允许。
2. **QEMU**：dm_tee 回归照常通过；ivshmem 门禁照常通过。如果能用 `hsm_test` 简单驱动一次被拒的 UNMAP，就加进 dm_tee 的 want。
3. **全量关卡②**。

## 模式

不新增结构。在现有的 MEM_REGION 前置检查（状态、调用方）里多加一个守卫条件。

## RED 之后补定

RED 只改了 `tests/host/hypercall_test.c`，加了一个 case `test_mem_region_tee`，共 444 条断言（新增 36 条，此前 408 条）。RED 提交 `970272de`，在 develop `a937669f` 上。

- **RAM 范围**：用 `vm_config.mem_base/mem_size`，也就是 ADR-0038 已经用来限制 MAP 的那个 RAM 窗口。ivshmem 的 BAR 在 MMIO 窗口里，可以和 RAM 分开。
- **退一步方案不可行**：
    - DM 在 `launch_create` 里先登记 TEE，之后才 MAP RAM；
    - ivshmem 的 `bar2_sync` 会在 VM 运行中 UNMAP 和 MAP BAR2。
- **客户端判定**：~~用 `target->config->tee`。它是 common 状态，只有登记成功才为真，TEE off 或 create 时清掉。静态客户端不在范围内。~~
  2026-12-26 补：改用 `vm_tee_client`（Service VM、设备模型的客户端、板级配置的静态客户端），见[OP-TEE 中介层随机测试](2026-12-26-optee-med-fuzz.md)。
- **只在 STARTED 时拒绝**：
    - OP-TEE 只能从 guest 自己的调用里得知物理地址，所以登记之后还没运行过的 VM 不持有任何物理地址。
    - CREATED 的 VM 正是这种情况，包括 reset 之后：reset 会先 VM_DESTROYED，再重新登记。
    - 这样 launch 时的 MAP 和 HSM SET_MEMSEG 的回滚都照常可用。
- **op**：凡是碰到客户端 RAM 的 op 一律拒绝（UNMAP、MAP、PROTECT），回 HC_EBUSY，不做页表遍历。
    - 覆盖 MAP 在 arch 层本来就会被拒，这里再拒一次，不依赖 arch 的语义。
    - PROTECT 不会威胁 OP-TEE 持有的物理地址；一并拒绝是为了简单，今天也没有人发 PROTECT。
- **过度拒绝**：reset 之后重新登记如果因为没有空位而失败，`config->tee` 仍为真，guard 会一直拒绝到 destroy。这是安全的方向。
- **不改 ABI、HSM、DM**：EBUSY 本来就是有文档的"现在不行"。只改了 hypervisor，gate 镜像不用换。
- **QEMU**：不加 want。
    - 要驱动一次被拒的 UNMAP，得先暂停 VM2、改 hsm_test、重建镜像，还会和 DM 自己的 pause 抢。
    - guard 已由 host 测试覆盖。
    - dm_tee 和 dm_tee_full 作为回归照跑。

### 审查后补定（第 2 轮）

- **中介层也限定在 RAM 窗口（审查 minor 1）**：
    - `optee_ram_pa` 原来接受任何 RW Normal-WB 的 Stage-2 叶子，包括 MMIO 窗口里的 ivshmem BAR2。
    - 现在 `ipa` 必须落在 `vm[id].config->mem_base/mem_size` 里，否则拒绝。
    - 这样中介层眼里的"RAM"和守卫保护的 RAM 是同一个范围。
- **审计**：合法的共享内存来源都在窗口内：
    - VM0 的 0x40000000+768MB，和 DTS 的 memory 节点一致；
    - VM1 的 256MB；
    - VM2 由 DM MAP 的 RAM；
    - SVM guest 的 2MB。
- **顺带堵上一个审查没点名的洞**：ADR-0036 的 peer 窗口（0x1_0000_0000）把 VM1 的 RAM 以 RW-WB 映射给 VM0，原来 VM0 可以把 VM1 的物理地址交给 OP-TEE。
- **这个限定没有 host 测试**：vmexit.c 有内联汇编和 arch 头文件，测不了。只靠 QEMU 回归证明它不误伤：tee、tee_clients、xtest2、dm_tee、dm_tee_full 五个 case。拒绝路径（真的把 BAR2 或 peer 窗口的页交给 OP-TEE）没有 QEMU 用例，记成缺口（2026-12-15 已用 io_req 页补上，见[窗口外探针报告](../../reports/2026-12-15-tee-probe-outside-ram.md)）。
- **边界断言（审查 minor 3）**：hypercall_test 从 444 条增加到 450 条，覆盖最后一页、恰好贴着窗口两侧的范围、以及回绕的范围。这 6 条在第 1 轮的 feat 上本来就通过；改坏 `overlaps()` 的两个变体都能被它们抓到。

### 最终提交

- 第 1 轮：feat `6b1fbb76`、test `5da7a8da`（只有 MEM_REGION 守卫）。
- 第 2 轮（本节上面的补定）：feat `5dcbcd09`（加 `optee_ram_pa` 的窗口限定）、test `5c0da09e`（加 6 条边界断言，450 条）。关卡② 在 `5c0da09e` 上跑。
