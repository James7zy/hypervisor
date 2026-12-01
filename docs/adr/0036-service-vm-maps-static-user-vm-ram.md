# Service VM 映射静态 User VM 的 RAM

> **Status:** Accepted（架构师，2026-12-01）。**归属:** XL-017（[H-246](https://linear.app/jamestam/issue/H-246)），
> 批次 DM-Core（静态部分）。**前提:** [[0024-device-model-reuse-acrn-contract]]、[[0026-initial-stage2-ram-authorization]]、
> [[0035-abi-v1-freeze]]。

virtio 的 virtqueue 和数据缓冲区在 guest RAM 里，用户态 DM 必须能读写。ACRN 里 User VM 的内存由 DM 在 Service VM
里分配，天然可见；本工程静态配置的 VM1 的 RAM 是 hypervisor 分配的独立物理区（与 VM0 同 IPA、不同 PA），
VM0 的 Stage-2 里没有它。DM-Core 静态部分的出口（VM1 的 hvc0 由 DM 提供）因此做不成。

**Decision:** Service VM 的静态配置可以声明一个“对端 RAM 窗口”：`peer_ram_vm`（对端 VM 的配置下标）与
`peer_ram_ipa`（窗口在 Service VM 里的 IPA）。hypervisor 在 Service VM 的 Stage-2 里把对端的整段 RAM 映射到
这个窗口，Normal WB、读写、**不可执行**。HSM 从自己的设备树节点得知窗口，用新的 ioctl 报告对端 RAM 的
guest 物理基址与长度，用 `mmap` 把窗口交给 DM；DM 的 `paddr_guest2host()` 在这段里做线性换算。ABI 因新增
ioctl 升到 **1.1**（ADR-0035：只追加，minor 加一）。

```mermaid
flowchart LR
    subgraph VM1["VM1"]
        G["guest RAM<br/>IPA 0x40000000，256 MB"]
    end
    subgraph PA["物理内存"]
        P["0xC0000000 起 256 MB"]
    end
    subgraph VM0["VM0（Service VM）"]
        W["窗口 IPA 0x1_0000_0000<br/>Normal WB，RW，XN"]
        H["HSM：VM_RAM ioctl + mmap"]
        D["hyper-dm：paddr_guest2host(gpa)<br/>= hva + (gpa − 0x40000000)"]
    end
    G -->|VM1 Stage-2| P
    W -->|VM0 Stage-2| P
    H --> W
    D --> H
```

## Considered Options

- **静态窗口映射对端 RAM（选中）**：与 ACRN 的信任模型一致（Service VM 本就能看到 User VM 的内存），实现小：
  一个配置字段、Stage-2 多一段映射、HSM 一个 ioctl 和 `mmap`。DM 的 virtio 代码（vendor 自 ACRN）按原样
  直接读写 guest 内存，不用拷贝。
- **restricted-dma-pool 共享区**：VM1 的 virtio 缓冲区只来自一小块共享内存，隔离更好。否决（当前）：要改
  guest 设备树与 swiotlb，DM 侧要多一层拷贝，ACRN 的后端代码不能原样用；以后有“Service VM 不可信”的需求时
  再议。
- **每次访问走 hypercall 拷贝（`HC_VM_GPA_COPY`）**：否决：每个描述符一次陷入，virtio 吞吐不可接受，也偏离
  ACRN。
- **把窗口编成新的 hypercall 查询**：否决：窗口是静态配置，设备树已经在描述 Service VM 的平台；HSM 从设备树
  读即可，不必为它占一个调用号。

## Consequences

- **隔离边界变化**：Service VM 能读写 VM1 的全部 RAM。这是 ACRN 模型的既有前提（Service VM 受信）。
  只有 Service VM（`vm_configs[0]`）的配置能声明窗口，`stage2_build` 拒绝其他 VM 的声明，对端自己的 RAM
  配置也要合法；User VM 的 Stage-2 不变（host 检查断言 VM1 没有窗口叶子），HSM 侧的负例是 VM1 的
  `VM_RAM` 返回 `ENODEV`。
- **设备树契约**：Service VM 的 `hyper,hsm` 节点（与 upcall 中断同一个节点，ADR-0035）带
  `hyper,peer-ram = <vmid gpa_hi gpa_lo ipa_hi ipa_lo size_hi size_lo>`；没有这个属性就没有窗口。它与
  `board.h` 的 `BOARD_PEER_RAM_IPA`、对端 RAM 配置必须一致。
- **用户态映射**：HSM 只接受共享、不可执行的 `mmap`（私有映射会写时复制、脱离 guest 内存）。
- **不能转手**：`HC_VM_MEM_REGION` 的 MAP 源只接受调用者自己配置的 RAM 区间（HV-039），窗口里的页不能被
  Service VM 再映射给第三个 VM。
- **不可执行**：窗口映射为 XN，Service VM 不能执行对端内存。
- **一致性**：两边都是 Normal WB 内部可共享，硬件保证一致；Service VM 侧用户态映射同样是 WB。
- **只有一个对端**：配置只有一个窗口字段，够静态的 VM1 用。多个静态 User VM 时改成数组；动态 VM 走
  ACRN 的路（DM 自己分配内存，DM-004/通用），不用这个窗口。
- **板级常数重复**：窗口 IPA 与对端 RAM 的 guest 基址在 `board.h` 与 Service VM 的设备树里各写一次；改动时
  两处一起改（设备树注释指向 `board.h`）。
- **ABI 1.1**：host、SVM hcall 场景、Linux gate 的版本期望一起改到 1.1。
