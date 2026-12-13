# 每 VM 的 vCPU 数

- 来源：HSM affinity ABI 1.8 与 DM 的 `guest_dt.nr_vcpus` 早已按“每 VM 有自己的 vCPU 数”设计（≤ 8），
  hypervisor 却只接受恰好 `VCPUS_PER_VM`（= 2）。2026-12-13 决定补上，对应 ACRN 的 `vcpu_num`；
  Jira 无对应 issue（不新建），进展记到 HV-201（ARM 调度器，HV-003）。
- 风险：中。改动面是 vGIC / PSCI / ITS 里所有面向 guest 的 vCPU 上界；切片 1 不改任何 VM 的现有行为。
- 时间盒：2026-12-13 至 2026-12-15（三天，参照 HSM per-VM consumers 与重启分批写回两个切片各一天的节奏）。
  到期未完成的部分记为已知缺口。
- 状态：切片 1、切片 2 完成（2026-12-13）。

## 背景与决定

`VCPUS_PER_VM` 同时是两件事：数组容量（`struct vm.vcpu[]`、vGIC 重分发器帧、ITS 的 LPI 位图），
以及每个 VM 对 guest 声明的 CPU 数（GICR 帧数与 `GICR_TYPER.Last`、PSCI CPU_ON 的 Aff0 上界、
IROUTER / MAPC 的合法目标、SGI 广播掩码、affinity 超调用的 `nr_vcpus`）。
两者拆开：`VCPUS_PER_VM` 只留作容量，每个 VM 的数量放进 `vm_config.nr_vcpus`。

- 下标 `≥ nr_vcpus` 的 vCPU 槽永远 `VCPU_OFF`，不入队、不放置，guest 也看不到。只遍历全部槽、对 OFF
  槽本来就无操作的循环（暂停确认、销毁清扫、shell 列表等）不用改。
- `vm_init` 校验 `1 ≤ nr_vcpus ≤ VCPUS_PER_VM`，只检查前 `nr_vcpus` 个 `vcpu_pcpu`。
- 静态 VM 的数量由板级配置给出；post-launched VM 的数量由 device model 在 `VM_SET_AFFINITY`
  时给出（`a[2]`，必须 `1..VCPUS_PER_VM`），下次 `VM_CREATE` 恢复为板级值，与 affinity 的处理一致。

设计模式：沿用现有的配置表（`vm_config`，ACRN `acrn_vm_config.vcpu_num` 的对应物），不引入新结构；
不采用“每 VM 一个 vCPU 拓扑描述对象”（Builder）：现在只有数量这一维，多一层间接没有收益。

## 设计

切片 1（容量不变，仍为 2）：

1. `vm_config` 加 `u8 nr_vcpus`，所有板级配置显式写 2；`vm_init` 校验 `1..VCPUS_PER_VM`，`vcpu_pcpu`
   仍逐项检查全部槽位（有些按槽循环的代码也会用 OFF 槽的项索引 `percpu[]`，如 `vgic_lr_clear_vcpu`）。不设“0 表示容量”的默认：容量升到 4 时，漏写的配置会静默多出两个放在 pCPU0 的 vCPU。
2. 面向 guest 的上界改用 `m->config->nr_vcpus`：GICR 帧（超出的帧 RAZ/WI，`Last` 在 `nr_vcpus - 1`）、
   PSCI CPU_ON / AFFINITY_INFO、IROUTER 目标、vITS 的 MAPC / SYNC 与 guest 自己写进集合表的项、SGI 目标列表循环、
   `HC_IO_REQ_DONE` 的 vCPU 下标；x86 的 SIPI 目标、兄弟 vCPU 共 pCPU 检查、CPUID 拓扑（leaf 1 / 0xB /
   0x80000008）与启动信息里的 CPU 数。SGI 的 IRM 掩码保持按容量算：目标循环已经止于 `nr_vcpus`。
3. 放置：`vm_has_pcpu`、`vcpu_for_pcpu` 与 affinity 冲突检查只看前 `nr_vcpus` 个。只读 vCPU 状态的循环
   （暂停确认、销毁清扫、LR 清理、shell 统计以外的列表）不改：多出的槽永远 OFF，对它们无操作。
4. `HC_VM_SET_AFFINITY` 的 `a3` 接受 `1..VCPUS_PER_VM`（原来只接受恰好 `VCPUS_PER_VM`，新 ABI 是旧的超集），
   VM 保持该数量直到下次 `VM_CREATE` 恢复板级值（`launch_cfg` 整体复制）。
5. host 测试：`nr_vcpus = 1` 的 VM 覆盖上面每一处，另测数量 0 被拒、`VM_CREATE` 恢复板级数量；20 个变异体杀死 16 个。存活的 4 个：`vm_init` 的启动校验
   （没有 host 测试入口；真实配置的范围由 `stage2_build_test` 检查），以及 x86 `vintr.c` / `vm_x86.c` 的三处
   （无 host 测试，容量为 2 时与原代码等价，由 x86 QEMU 门禁覆盖 2 vCPU 路径）。

切片 2（容量 4）：

1. `VCPUS_PER_VM` 4，`SCHED_Q_MAX` 16（`sched.h` 的断言）；EL2 镜像余量由 Stage-2 表池移出镜像提供。
2. `vpsci.c` 的 CPU_ON 认领改为 CAS（代码里的 shortcut 注明“VCPUS_PER_VM 增长时先做”）。
3. DM 的 `GUEST_NR_VCPUS` 与 VM2 的放置给出 4 个 vCPU（affinity 超调用在切片 1 已接受 1..容量）。
4. 验证：`make test-linux` 中 VM2 以 `--cpu_affinity 2,3,2,3` 启动，Linux 的 `/sys/devices/system/cpu/online`
   为 `0-3`（CPU 只有真正跑起来才上线），然后关机。

实际落地（切片 2）：

- 板级默认数量不变（都是 2，`GUEST_NR_VCPUS` 仍为 2）：门禁里多个场景用 `--cpu_affinity 3,2`，改默认会牵动它们。
  4 个 vCPU 只经 `--cpu_affinity` 给出；DM 在 `vmctx.nr_vcpus` 记下 HSM 接受的个数，设备树按它生成 CPU 节点，
  HSM 拒绝时保持 0（即配置的数量）。
- CPU_ON 认领：`struct vcpu.on_claim`，CAS 0→1 后才写目标的寄存器；失败方答 ON_PENDING；状态发布或拒绝后释放。
  没有引入新的 vCPU 状态：认领只在 CPU_ON 内部可见，调度器与状态机不需要知道。
- `vgic_v3_mmio.h` 静态断言 `VCPUS_PER_VM <= NR_CPUS`：一个 VM 的重分发器帧必须落在 GICR 窗口里。
- EL2 镜像：linux_smmu 结束于 0x40141000（表池已移出镜像）；RK3588 结束于 0x401e8000，仍在限制内。
- 门禁镜像：门禁的 Service VM initramfs 里是预编译的 `/hyper-dm`，第一次门禁用的是旧 DM。旧 DM 的设备树只有
  2 个 CPU、2 个 GICR 帧，而 hypervisor 把 `Last` 放在帧 3，Linux 走出映射范围，在 `gic_iterate_rdists` 崩溃。
  因此按换镜像流程只替换 `/hyper-dm`：initramfs 由 04be9a5f 变为 af2e784d，其余条目逐字节不变；
  develop 的 DM 构建与旧镜像里的二进制逐字节一致，可见只有设备树数量这一处差别。

## 验证

- 每个切片：`make host-test`、六项门禁（`gates.sh`）、关卡② 独立审查、变异测试。
- 切片 2 另加 `make test-linux` 中 VM2 的 4 CPU 断言。

## 不做

- 每 VM 超过 4 个 vCPU、MPIDR 的 Aff1 及以上层级（Aff0 足够到 16）。
- x86 后端的多于 2 个 vCPU：容量是公共的，x86 的配置写 2；x86 DM 的 CPU 数仍是 `GUEST_NR_VCPUS`（ACPI / MP 表
  只描述 2 个）。`HC_VM_SET_AFFINITY` 对 x86 也接受至多 4，guest 可能对表外的 APIC ID 发 SIPI，所以 `start_ap`
  与 PSCI 一样先认领目标（关卡② 审查指出）。x86 上真正用到 4 vCPU 另起。
- vCPU 热插拔、运行中改数量。
