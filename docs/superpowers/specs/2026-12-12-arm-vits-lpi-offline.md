# ARM vITS：vCPU 下线时，列入 LR 的 LPI 改投到 MOVI 后的目标

## 背景与决定

`vgic_cpu_off` 把 vCPU 列表寄存器里仍 pending 的中断交出去：SPI 按路由改投；LPI 一律留在这个 vCPU 的 pending 集合里，
等它下次 CPU_ON（[CPU_OFF 时的 LPI](2026-12-12-arm-vgic-cpu-off-lpi.md)，代码里记为 `shortcut:`）。

Linux 让 CPU 下线（`echo 0 > /sys/devices/system/cpu/cpuN/online`）时，先在 `irq_migrate_all_off_this_cpu` 里把这个 CPU 的
中断迁走（ITS 驱动发 `MOVI`），然后才发 PSCI CPU_OFF。如果某个 LPI 在迁走前已被放进这个 vCPU 的 list register：
- `MOVI` 不动已列入的副本（`lpi_move`），所以它仍留在这个 vCPU 的 list register 里；
- 下线前这个 CPU 已关中断，取不到它；
- CPU_OFF 时它又被留给这个 vCPU，要等 CPU 重新上线才送达。

对一个边沿触发的直通 MSI 来说，这就是丢中断：等它完成的驱动（网卡、NVMe）会卡住，直到那个 CPU 再上线。
CPU 热插拔是 Linux 的常规操作，原 spec 写的触发条件（guest 让 CPU 长期下线，而直通 MSI 仍可能落在它的 LR 里）已经满足。
KVM 也处理这种情况：vCPU 退出时，仍 pending 的中断按新目标挪到新 vCPU 的列表里（`vgic_prune_ap_list`）。

决定（2026-12-12）：为每个 LPI 记下最后一次 MAPTI、MAPI 或 MOVI 把它发往的 vCPU。CPU_OFF 时，列入 LR 的 LPI 改投到
那个 vCPU；仍指向自己或没有记录的，照旧留下。

时间盒：半天。属于 epic HV-3。

## 设计

- `struct vits` 加 `lpi_to[VCPUS_PER_VM][VGIC_LPI_WORDS]`，布局与 `lpi_pend` 相同。一个 LPI 只在它目标 vCPU 那一行置位，
  每个 vCPU 1 KB，每个 VM 2 KB。
  - 先试过每个 LPI 一个 u8，每个 VM 8 KB，3 个 VM 时 linux_smmu 镜像压到了 SVM 内存（链接器断言）。
  - 按位图存储之后，linux_smmu 离上限还剩约 4 KB。
- 在 vITS 锁内更新：
  - MAPTI / MAPI 写入 ITE 成功后，记为 collection 当时指向的 vCPU；collection 未映射则记为无；
  - MOVI 记为新 vCPU；
  - DISCARD 清除；
  - `vits_vm_init` 全部清零。
- `vits_lpi_vcpu(m, intid, &vcpu)` 在 vITS 锁下读出目标；没有记录，或目标 vCPU 的 redistributor 没开 EnableLPIs
  （MSI 和 INT 也要求它开着），返回 false，不改 `*vcpu`。
- `vgic_cpu_off` 对 LPI 先查这个目标：是别的 vCPU 就 `vgic_inject_spi` 过去（与 SPI 改投同一条路，目标 OFF 时只留
  pending 位）；是自己或没有记录，照旧留下。`vgic_cpu_off` 调用时不持锁，vITS 锁在这里不形成新的锁序。
  2026-12-27 补：~~是别的 vCPU 就 `vgic_inject_spi` 过去~~ 列在 LR 里的 LPI 先放回自己的待决集合，再和集合里原有的一起经 `vits_lpi_off` 在 vITS 锁下移到目标（MSI 置待决也在这把锁里），所以查目标和置待决之间插不进 DISCARD、CLEAR 或 MOVI。锁序是 vITS 锁 → `spi_lock`，一次一个。见[vITS 多线程测试](2026-12-27-vits-race-test.md)。

设计模式：不引入新结构。目标表与 `lpi_pend` 同构，`vgic_cpu_off` 里 LPI 与 SPI 改投用同一个分支。

## 验证

- host 测试 `tests/host/vits_test.c`（ASan/UBSan）：
  - MAPTI 后的目标就是 collection 指向的 vCPU；MAPI 同样；从未映射的 LPI、MAPTI 到未映射 collection 的 LPI、
    目标没开 EnableLPIs 的，都返回 false，并且不改 `*vcpu`；
  - MOVI 后目标随之改变；DISCARD 后返回 false；
  - VM 重新初始化后，上一个 VM 的记录被清掉；
  - 随机部分：抽查命令用到的 LPI，每个至多在一行置位，返回的 vCPU 都在本 VM 范围内，命中有记录的超过 100 次。
- smmu 场景（`test-qemu-smmu`，两个变体）第 4 步最后一项：
  - 事件移到 vCPU1，vCPU1 设 PMR 0x90，edu 发一次，50 ms 内不进来（列在 vCPU1 的 LR 里）；
  - MOVI 回 vCPU0，50 ms 内仍不进来（副本留在 vCPU1）；
  - vCPU1 CPU_OFF，AFFINITY_INFO 报 OFF；
  - LPI 必须在 200 ms 内在 vCPU0 上取到，期间 vCPU1 一直下线（vCPU1 取到的计数不变）；
  - 最后重新开 vCPU1，后面的随机部分照旧有一个在线的 vCPU1（评审发现：否则发往 vCPU1 的命令只堆在 OFF 的 pending 集合里）。
- 变异：
  - host 9 个全部 FAIL：MOVI 不更新、DISCARD 不清、不清其他行、MAPTI 总记 vCPU0、无记录时当成 vCPU0、VM 初始化不清零、
    写错行、不查 EnableLPIs、MAPTI 到未映射 collection 时记成 vCPU0；
  - QEMU：`vgic.c` 换回原版后，smmu 场景在检查 P 处 FAIL。

## 不做

- shortcut：以下情况不跟着改目标：MAPC 重映射或取消映射 collection、不经 DISCARD 的 MAPD V=0、MAPTI 覆盖了原来指向
  这个 LPI 的 ITE、guest 直接在内存里改写 ITE。Linux 对在用的 LPI 不做这些：迁移事件用 MOVI，MAPD V=0 前先 DISCARD，
  只在 CPU 上线时映射新 collection。这两种情况下，LPI 投到它最后一次被发往的 vCPU。列入 LR 的副本本来就是已经发生的中断，
  投到一个在线的 vCPU 上不会丢。如果有 guest 需要更准确的目标，就改成每个 LPI 记一个 ICID。
- `lpi_move` 仍不收回目标 vCPU 在线时已列入的副本：它照常在原 vCPU 上送达，只是晚一点，不会丢。
- vCPU 退出时（非 CPU_OFF）不迁移已列入的副本。
- 内存预算：linux_smmu 镜像离 0x40200000 的链接断言只剩约 4 KB，下一个每 VM 2 KB 以上的数组就会在链接时报错。
- RK3588 未跑。
