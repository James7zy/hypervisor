# DM-008：virtio-blk 后端 —— 设计

> 2026-12-02。关卡①评审 approve with changes（3 major、4 minor），已并入下文“关卡①修订”。Linear [H-160](https://linear.app/jamestam/issue/H-160)（批次 DM-Core 设备部分）。前提：DM-006（virtio 核心与
> virtio-mmio）、DM-005（中断线表，线即槽）、DM-003（DM 拉起的 VM2 的生命周期）。票面验收写 “VM1”，DM 拉起并挂设备的是
> VM2（ADR-0038），按 VM2 验收。

## 目标

DM 给 VM2 一个由 Service VM 里的镜像文件支撑的 virtio-blk 设备；VM2 挂载上面的 ext2 文件系统、读写，校验和一致，
数据经 guest 重启仍在。

## 决定

1. **后端**：`devicemodel/hw/virtio_block.c`（ACRN 同名），一个队列（64 项），文件后端，**同步** I/O：在 DM 唯一的线程里
   `preadv` / `pwritev` / `fdatasync`。ponytail：ACRN 的 `block_if` 线程池与异步完成在吞吐成为问题或 DM 有了多线程事件循环时再做；
   同步时，一个请求的磁盘时间就是该 vCPU 等 io_req 的时间。
2. **特性**：`VIRTIO_F_VERSION_1`、`VIRTIO_BLK_F_FLUSH`、`VIRTIO_BLK_F_SEG_MAX`（每链 32 段）；可选 `--vblk-ro` 不做（不需要）。
   配置空间：`capacity`（512 字节扇区数）、`seg_max`。不提供 `SIZE_MAX`、`BLK_SIZE`、多队列、`DISCARD`、`WRITE_ZEROES`。
3. **请求**（virtio 1.x 5.2.6）：链 = 16 字节请求头（设备只读）+ 数据段 + 1 字节状态（设备可写，最后一段）。
   - `T_IN` 读、`T_OUT` 写、`T_FLUSH` → `fdatasync`、`T_GET_ID` → 返回 `"hyper-vblk"`（20 字节，不足补 0）；其他类型 → `UNSUPP`。
   - **校验（guest 可控）**：至少 2 段；头段可读且 ≥ 16 字节；状态段可写且 ≥ 1 字节；读请求的数据段都可写、写请求的都可读；
     `sector + 数据长度/512` 不溢出且不超过容量；数据长度是 512 的倍数。不满足 → `IOERR`，不碰文件。
   - `used.len` = 写进 guest 的字节数（读：数据 + 状态；其余：1）。
4. **DM 用法**：`--kernel ... --vblk <镜像文件>`；与 `--vcon` 一样从中断线表分线、由线推出窗口；打开文件 `O_RDWR`，容量 = 文件大小 / 512
   （不是 512 倍数 → 拒绝）。guest 复位时（DM-003）`virtio_mmio_reset_all` 照常复位它；文件内容就是持久状态。
5. **内核配置**：`CONFIG_VIRTIO_BLK=m`、`CONFIG_EXT2_FS=m`（关 `EXT2_FS_XATTR`，免得要 `mbcache.ko`），与已有的 virtio 模块一样
   由 gate `insmod`。重建 Image 与模块，`tests/linux-gate.sha256` 两行都更新；`guest/linux-6.12-qemu_virt.config` 同步。
6. **镜像**：主机上 `mke2fs -t ext2 -b 1024 -d seed/ disk.img 8M`，`seed/hello.txt` 内容固定，主机算好它的 md5 写进 gate；
   放进 VM0 initramfs 的 `/vm2/disk.img`（大部分是 0，压缩后很小）；VM2 initrd 加 `virtio_blk.ko`、`ext2.ko`。

## 关卡①修订（优先于上文）

1. **请求头先拷后验（TOCTOU）**：16 字节头先拷进 DM 本地结构，只校验、使用这份拷贝（另一个 vCPU 可以在校验后改 guest 内存里的
   `sector`，`pwritev` 越过文件末尾会让 VM0 tmpfs 里的镜像无限变大）。界限写成 `sector <= cap && nsec <= cap - sector`（也保证
   `sector × 512` 不溢出 `off_t`）。
2. **`--vblk` 可单独用**：有任何设备就传 `st`、打印停止统计；先分 console 再分 block（console 留在槽 0 / 线 97 / `virtio0`）。
3. **校验细则**：`vq_getchain` < 0 → 记一行、退出循环、不写状态（`last_avail` 已前移）；`n_iov` 上限 = `seg_max + 2` = 34；
   状态段必须可写且**长度恰为 1**，否则 `relchain(idx, 0)` 不写状态；512 倍数只约束 IN / OUT；GET_ID 要可写数据段，写
   `min(总长, 20)` 字节，`used.len = n + 1`；FLUSH 不看 `sector` 与数据段；`preadv` / `pwritev` 短读写或出错 → `IOERR`、`used.len = 1`
   （部分写入留在文件里）；长度 0 的 IN / OUT 是成功的空操作。同步 I/O 也意味着 guest 复位（DM-003）不会与进行中的请求竞争。
4. **gate**：两个设备——绑定前 `0x0003 1`、`0x0002 1`；`insmod virtio_blk` 后 block 设备状态 `0x0000000f`；`GICv3 98 Edge virtio1`
   计数 > 0；DM 输出行数按实际修正；`mkdir -p /mnt`。
5. **数据量与“rootfs”**：拷 `/bin/busybox`（约 2 MB，多段、多请求）进去比 md5；镜像里预置 busybox，`chroot /mnt /bin/busybox md5sum /hello.txt`
   ——满足票面“挂载 rootfs”的说法。`mke2fs` 固定 `-O ^ext_attr,^resize_inode -E root_owner=0:0`。

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/hw/virtio_block.c`、`include/virtio_block.h`（新） | 决定 1–3 |
| `devicemodel/core/main.c` | `--vblk`（只与 `--kernel` 一起）；分线、推窗口、注册 |
| `tests/host/virtio_block_test.c`（新） | 临时文件作后端，在假 guest 内存里摆链：读写往返、flush、GET_ID、越界 / 溢出 / 长度不是 512 倍 / 段方向错 / 段太少 → `IOERR`、未知类型 → `UNSUPP`、容量与配置读 |
| `tests/run_linux_xvm_test.py` | DM-003 那一步的 DM 加 `--vblk /vm2/disk.img`；VM2 里 `insmod virtio_blk ext2`、挂载 `/dev/vda`、`hello.txt` 的 md5 = 主机值、拷一份 `/init` 进去、`sync`、卸载、再挂载、md5 一致；重启后再挂载，拷贝仍在且一致 |
| `Makefile` | DM 与 host 测试加源文件 |
| `guest/linux-6.12-qemu_virt.config`、`docs/devlog/2026-11-06-linux-gate-rebuild.md` | 决定 5、6 |

```mermaid
sequenceDiagram
    participant G as VM2 virtio_blk
    participant HV as hypervisor
    participant DM as DM（virtio_block）
    participant F as /vm2/disk.img（VM0 tmpfs）
    G->>HV: QueueNotify（未映射 → 转发）
    HV->>DM: io_req
    DM->>DM: vq_getchain：头 / 数据 / 状态，校验
    DM->>F: preadv / pwritev / fdatasync
    DM->>DM: 写状态，vq_relchain
    DM->>HV: SET_IRQLINE 脉冲
    HV->>G: virtio 中断
```

## 设计模式

无新模式：后端是已有 `virtio_ops` 的又一个实现（Strategy，DM-006 引入）。放弃 ACRN 的 `block_if`（线程池 + 请求队列，Command / Active Object）——
同步 I/O 足够，见决定 1。

## 验收

- host：`virtio_block_test`（上表）。
- Linux gate ×3：上表 VM2 步骤，以及原有各步。`make test` 不受影响（只改 DM、内核配置与 gate）。

## 已知缺口

- 同步 I/O（决定 1）；单队列；没有 discard / write-zeroes；镜像只能是普通文件。
- 票面的“挂载 rootfs”按“挂载文件系统并读写”验收；以 `/dev/vda` 为根启动需要 virtio 驱动编进内核（会改变 VM1 的 `insmod` 用例），不做。

## 时间盒

1 天。
