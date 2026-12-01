# DM-004/通用 片 A：post-launched 槽位与放宽的 MEM_REGION

> 2026-12-02。结果见[切片报告](../reports/2026-12-02-dm004a-post-launched-slot.md)，设计见
> [spec](../superpowers/specs/2026-12-02-dm004-guest-ram-design.md)，决定见 [ADR-0038](../adr/0038-dm-launched-vm-ram-from-service-vm.md)。

## 做了什么

- `vm_config.load_order`：`VM_LOAD_STATIC`（默认）/ `VM_LOAD_POST_LAUNCHED`。
- post-launched 槽位启动时 EMPTY（只设 vCPU 归属）；Stage-2 不映射 RAM，自检坚持 0 字节 RAM；不能当对端。
- `HC_VM_MEM_REGION`：CREATED 可直接改；STARTED 须暂停且静默；EMPTY EINVAL；post-launched 的 MAP 限在 RAM 窗口内。
- Linux profile：VM2（post-launched，pCPU2/3，窗口 128 MB）；VM0 768 MB（`BOARD_SERVICE_RAM_SIZE`、DTS 的 `HV_VM == 0` 节点）。

## 怎么用

```c
[2] = { .load_order = VM_LOAD_POST_LAUNCHED, .arch.vmid = 3,
        .mem_base = 0x40000000, .mem_size = 128 << 20,   /* 窗口，不是分区 */
        .vcpu_pcpu = {2, 3}, ... },
```

## 怎么排查

- 对 post-launched VM 的 MEM_REGION 返回 EINVAL：映射超出了它的 RAM 窗口，或槽位还是 EMPTY（先 VM_CREATE）。
- VM2 启动后入口处停住：还没有给它 RAM（片 B 的 SET_MEMSEG）——取指的 Stage-2 fault 只停住该 vCPU。
- 控制台焦点切到 EMPTY 的 VM2 后敲很多字节会卡住（H-249）。

## 为什么这样做

- 用一个配置判别量（ACRN `load_order`）而不是 `ram_pa = 0` 的哨兵：PA 0 是真实地址（QEMU flash），哨兵会让建表
  把 guest RAM 映到闪存上。
