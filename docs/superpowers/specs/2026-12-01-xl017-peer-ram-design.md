# XL-017：Service VM 访问静态 VM1 的 RAM

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-246](https://linear.app/jamestam/issue/H-246)，批次 DM-Core（静态部分，DM-007 的前提）。
> 决定见 [ADR-0036](../../adr/0036-service-vm-maps-static-user-vm-ram.md)。

## 设计（本片）

- **配置**（`vm_config.h`）：`peer_ram_vm`（对端配置下标，0 = 无；Service VM 自己是下标 0，不会是对端）与
  `peer_ram_ipa`。Linux 双 VM 配置里 VM0 填 `1` 与 `BOARD_PEER_RAM_IPA`（`0x1_0000_0000`）。
- **Stage-2**（`stage2_build.c`）：校验窗口——声明者是 Service VM（`vm_configs[0]`）、对端存在且不是自己、
  对端 RAM 配置合法、IPA 页对齐、在 RAM 侧（≥ 1 GiB）、不越过 39 位 IPA、不与自己的 RAM 重叠——再把对端 `[ram_pa, ram_pa + mem_size)` 映射到窗口，Normal WB、RW、XN。
  `stage2_build_check` 把窗口里的叶子单独计数，要求恰好等于对端的 `mem_size`、属性恰为“RAM 块 + XN”。
- **ABI 1.1**：`HC_VERSION_MINOR 1`，`HV_HSM_ABI_MINOR 1`；新 ioctl `HV_HSM_IOCTL_VM_RAM`（17，`_IOWR`）：
  `struct hv_hsm_vm_ram { u32 vmid; u32 pad; u64 gpa; u64 size; }`——输入 vmid，输出对端 RAM 的 guest 物理基址与
  长度；没有窗口或 vmid 不对返回 `ENODEV`。
- **HSM**：加载时读自己节点的 `hyper,peer-ram = <vmid gpa(2) ipa(2) size(2)>`（只有 VM0 的设备树有）；
  `mmap`：偏移 = gpa − 基址，长度与偏移必须落在窗口内，只接受共享、不可执行的映射，`remap_pfn_range` 映射
  窗口的 IPA。
- **DM**：vmmapi 新增 ACRN 同名的 `vm_setup_memory(ctx)`（HSM 报告的 minor ≥ 1 才调用）：`VM_RAM` + `mmap` 整段；`paddr_guest2host()` 在
  `[gpa, gpa+len)` 落在这段内时返回 `hva + (gpa − base)`，否则 NULL。`main` 在 ATTACH 之后调用；`ENODEV`
  （没有窗口）不算错，其他错误打到 stderr。
- **测试设备**：`--test-dev` 映射成功后读 VM1 设备树开头（gpa `0x42000000`）的 FDT 魔数，打印
  `dm: vm1 guest RAM mapped, fdt ok`——证明 DM 读到的是 VM1 的内存。
- **测试工具**：`hsm_test <vm> vmram` 打印 `VM_RAM` 的结果（VM0：基址与长度；VM1：`ENODEV`）。
- 选用模式：配置驱动的静态映射（沿用 `dev_win` 的形态），HSM 是设备树 + 字符设备 `mmap` 的常规驱动写法；
  没有新抽象。

```mermaid
sequenceDiagram
    participant D as hyper-dm
    participant K as HSM
    participant S as VM0 Stage-2
    participant R as VM1 的物理 RAM
    D->>K: VM_RAM(vmid 1)
    K-->>D: gpa 0x40000000，size 256 MB
    D->>K: mmap(offset 0, 256 MB)
    K->>K: remap_pfn_range(窗口 IPA 0x1_0000_0000)
    D->>S: 读 hva + 0x02000000
    S->>R: PA 0xC2000000（VM1 的 DTB）
    R-->>D: d00dfeed
```

## 不做

- 多个对端、动态 VM 的内存（DM-004/通用）。
- 窗口的运行时撤销（VM1 不会被销毁；HV-045 动态 VM 时再议）。

## 验收

- host `stage2_build_test`：带窗口的 VM0 配置构建成功且检查通过；窗口里少一页、多一页、属性不对（可执行）、
  与自身 RAM 重叠、对端是自己 / 不存在，都被拒绝。
- host `hypercall_test`、SVM hcall 场景：版本 1.1。
- Linux gate：VM0 `hsm_test 0 vmram` 报 `gpa 0x40000000 size 0x10000000`；VM1 `hsm_test 1 vmram` 报 `ENODEV`；
  `hyper-dm --test-dev` 打印 `guest RAM mapped, fdt ok`；各步骤的 `ABI 1.1`。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿。
