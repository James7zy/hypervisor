# OP-TEE NS 虚拟化下 xtest 的 OUT_OF_MEMORY：每个 guest 只有 TA 池的 1/N

## 现象

经 hypervisor 跑 `xtest -l 0`，1006（os_test 命令 5）、1008.2、1016 回 `TEEC_ERROR_OUT_OF_MEMORY`。
看起来像中介层拒绝了 `SHM_ALLOC`（中介层拒绝时正是回 `TEE_ERROR_OUT_OF_MEMORY`）。

## 原因

不是中介层。安全世界日志里每次失败都是 `E/LD: populate_segments ... sys_map_zi` 加
`ldelf failed with res: 0xffff000c`：ldelf 给 TA 的零初始化段映射安全内存失败，这条路不走 RPC。
OP-TEE 开 `CFG_NS_VIRTUALIZATION` 后，每个 guest 分区的 TA RAM =
TA 池 ÷ `CFG_VIRT_GUEST_COUNT` − 分区核心 RW − 页表（`core/arch/arm/kernel/virtualization.c` `get_ta_ram_size`）。
QEMU 默认 `CFG_TZDRAM_SIZE=0xf00000`、`CFG_VIRT_GUEST_COUNT=4`，同时开两个 TA（1006 从 TA 里再开一个）或大 TA 就超了。

## 怎么区分

- 安全日志有 `sys_map_zi` / ldelf `0xffff000c`：OP-TEE 分区内存，调 `CFG_VIRT_GUEST_COUNT` 或 TZDRAM。
- 没有这些、而 OP-TEE 打印 RPC 分配失败或 `mobj` 失败：再查中介层对 `SHM_ALLOC` 的拒绝（`optee_med.c` `shm_alloc`）。

## 顺带

- 最小 supplicant 对 `RPC_CMD_FS` 必须回 `ITEM_NOT_FOUND` 而不是 `NOT_SUPPORTED`，否则 OP-TEE 不再试 REE FS 存储
  （见 [2c spec](../superpowers/specs/2026-12-09-arm-optee-rpc-shm.md)）。
- pkcs11 全部 `CKR_DEVICE_ERROR`：没把 OP-TEE 自带的 pkcs11 TA（`optee-out/ta/pkcs11/*.ta`）装进 `/lib/optee_armtz`。
- socket 用例 `COMMUNICATION`：rootfs 没起 `lo`。
