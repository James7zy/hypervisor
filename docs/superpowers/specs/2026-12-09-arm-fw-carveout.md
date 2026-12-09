# ARM 固件保留内存（carveout）的 Stage-2 保护

> 2026-12-09。**来源**：路线图 HV-014（Jira HV-131，原 Linear H-122）“安全内存 carveout 的 Stage-2 保护”。
> **风险**：R2（改所有 VM 的 Stage-2 建表校验与运行时映射入口；漏一条路径就让 VM 读写 TF-A / TEE 的内存）。
> **时间盒**：1 个工作日。**状态**：已实现，关卡② approve（2026-12-09）。

## 选题（架构师裁定）

HV-029（set/way）关闭后，ARM 列剩下的票原先都判为“等 RK3588”。逐条复核（2026-12-09，停止钩子要求）：

| 票 | 能否在 QEMU 上做 | 裁定 |
|---|---|---|
| HV-014 carveout（HV-131） | 票里的“TF-A 协商接口”在真机上就是 DT `/reserved-memory`（BL31、OP-TEE 的 no-map 区），由板级移植时写进板级配置；**Stage-2 侧的保护与固件无关**，用假定的 carveout 就能在 QEMU 上验收 | **本片** |
| HV-020 GICv4（HV-114） | 票里写明“先查 RK3588 TRM，硬件不支持就删票”；QEMU 的 TCG GICv4 能跑，但是否做取决于真机 GIC | 保持待确认 |
| HV-010/ARM-b OP-TEE 中介（HV-34） | 验收定义在 RK3588 + TF-A + OP-TEE 上 | 不做 |
| HV-013 FWB（HV-274） | QEMU cortex-a72 无 FEAT_S2FWB | 不做 |

## 现状（读代码核实）

- 板级没有“固件保留内存”的概念。hypervisor 不解析主机 DT，内存布局全部来自 `board.h` 与 `vm_configs.c`。
- VM 的 Stage-2 映射只有两个入口：建表 `stage2_build`（静态 RAM、`dev_win` 设备窗口、Service VM 看 peer VM 的 RAM 窗口），
  运行时 `stage2_region_op(MAP)`（DM 的 `HC_VM_MEM_REGION`、`HC_DEV_ASSIGN` 的平台设备、PCI BAR）。
- 运行时 MAP 的 PA：`HC_VM_MEM_REGION` 只能给调用方自己 Stage-2 里的 RAM 页；平台设备与 PCI BAR 是板级 / hypervisor 选定的设备地址。
  SMMU 的映射跟随 Stage-2（`iommu_vm_map`），静态 VM 的 SMMU 域只在建表成功后建立。
- 已有同类机制：`BOARD_HYP_MMIO`（hypervisor 自留的 MMIO，`HC_DEV_ASSIGN` 回 EPERM）。

## 决定

### D1 板级列表 `BOARD_FW_CARVEOUT`

`board.h` 给出固件保留的物理区间（`struct vm_dev_window` 的初始化列表，size 0 表示无）。qemu_virt 没有 EL3 固件，
列表为空；测试配置 `CONFIG_SVM_CARVEOUT` 假定 VM1 的 RAM 与 QEMU 的安全 UART 页（0x09040000，本来就属于安全世界）是 carveout。
RK3588 板级移植时按 DT `/reserved-memory` 的 no-map 区填写（BL31、OP-TEE）。

判定函数 `fw_carveout_hit(pa, len)` 放在 `mmu/fw_carveout.h`（static inline，建表代码与运行时入口共用，host 测试直接编译）。

### D2 建表时拒绝

`stage2_build` 与自检 `stage2_build_check` 都要求：静态 VM 的 RAM（`ram_pa`..+`mem_size`）、每个 `dev_win`（GPA = HPA）、
Service VM 的 peer 窗口对应的 peer RAM 都不碰 carveout。违反时打印一行并返回 `S2_EINVAL`，沿用现有路径：
`VM%u arch init failed; VM left OFF`，其他 VM 照常运行。例外与现有“peer 无效”规则一致：若被拒的 VM 正是
Service VM 的 peer（Linux 配置中 VM0 的 `peer_ram_vm = 1`），Service VM 的建表也被拒。post-launched VM 的 `ram_pa` 不用（RAM 由 DM 运行时给），不检查。

peer 窗口必须单独查（只查 peer 的 RAM，`ram_config_valid(p)` 已排除回绕）：peer VM 自己建表失败时，Service VM 仍会把它的 RAM
映进 peer 窗口。

### D3 运行时兜底

`stage2_region_op(MAP)` 拒绝 PA 碰 carveout 的映射（`S2_EINVAL` → `HC_EINVAL`），并打印一行。正常配置下走不到
（PA 只来自已校验的 RAM），它防的是以后新增的映射入口与板级列表写错（例如 `BOARD_PT_MMIO_DEVS` 列了 carveout 里的设备）。

### D4 guest 碰到时

carveout 从不出现在任何 VM 的 Stage-2 里，guest 访问对应 IPA 走现有的未映射路径（Service VM：s2-fault；user VM：MMIO 转发），
不新增代码。

### 设计模式对照

与 `BOARD_HYP_MMIO` 相同的“板级黑名单 + 入口校验”（GoF 无对应，C 里就是常量表）；不引入新抽象。放弃“在 `s2_map`
叶子写入处统一检查”：`s2_table.c` 是纯表操作、不依赖板级，分层会被打破。

## 验收

- host：`stage2_build_carveout_test`（新变体，`CONFIG_SVM_CARVEOUT`）：`fw_carveout_hit` 边界；VM1（RAM 在 carveout）建表失败、
  VM0 成功；`dev_win` 落在安全 UART 页被拒、相邻页通过；Service VM 的 peer 窗口指向 carveout 中的 VM1 被拒。`make host-test` 通过。
- QEMU：`make test-qemu-carveout`：VM1 被拒（日志行）、VM0 跑完、VM1 的程序没有输出（forbid）。
- 门禁：`make test`、`make test-linux`、x86 SVM / VMX。

## 关卡② 补充

独立评审 approve，5 条 minor：
1. 自检拒绝 carveout 的测试原先在空表上断言（空表本来就不通过），改为手工建出与 `stage2_build` 逐叶相同的表再断言；变异测试确认。
2. `peer_config` 原先对 peer 调 `fw_clear`，连 peer 的设备窗口也查了（且未经 `dev_config_valid` 校验回绕），改为只查 peer 的 RAM。
3. “其他 VM 照常运行”在被拒 VM 是 Service VM 的 peer 时不成立，已写进 D2（与现有 peer 规则一致）。
4. 见「不做」：启动镜像复制在建表前读 `ram_pa + boot_off`、写 `boot_copy_pa`，板级 carveout 写错时 EL2 可能在 TZASC 上 abort。
5. D3 的运行时兜底没有测试覆盖（stage2.c 不进 host 测试，QEMU 也无配置走到它）；以后可让测试配置把一个 `BOARD_PT_MMIO_DEVS`
   设备放进 carveout，期望 `HC_DEV_ASSIGN` 回 EBUSY 并打印拒绝行。

## 不做

解析主机 DT 的 `/reserved-memory`（hypervisor 目前不读主机 DT，板级静态配置是现有做法）；hypervisor 自身镜像与页池落在 carveout 里的检查
（板级链接脚本决定，移植时核对）；`HC_DEV_ASSIGN` 对 carveout 设备回 EPERM 而非 EBUSY（D3 兜底已拒绝，只是错误码）；启动镜像复制的源（`ram_pa + boot_off`）与目的（`boot_copy_pa`）不碰 carveout 的检查
（建表之前的 EL2 访问，不给 guest 映射；板级移植时核对，真要查需要 common 层的 arch 钩子）；真机验证（等 RK3588，按 R3 记为已知缺口）。
