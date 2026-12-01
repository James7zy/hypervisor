# DM-010：MMIO 设备注册表

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-dm010-mmio-registry.md)，设计见
> [spec](../superpowers/specs/2026-12-01-dm010-mmio-registry-design.md)。

## 做了什么

- `devicemodel/include/mem.h`、`core/mem.c`：ACRN 的 `register_mem` / `unregister_mem` / `emulate_mem`，
  `struct mem_range` 字段顺序与 ACRN 一致（含只接受不执行的 `flags`），handler 签名一致。
- `dm_emulate_mmio()` 先查表；未命中或设备失败按空总线处理，只记前 16 次日志。
- `devicemodel/hw/testdev.c`：`--test-dev` 时注册的测试设备（HSM 测试地址，读返回测试魔数）。

## 怎么写一个设备

```c
static int mydev_access(struct vmctx *ctx, int vcpu, int dir, uint64_t addr,
                        int size, uint64_t *val, void *arg1, long arg2)
{
    struct mydev *d = arg1;
    uint64_t off = addr - d->base;          /* 访问保证整段落在区间内 */
    if (dir == MEM_F_READ)
        *val = mydev_read(d, off, size);
    else
        mydev_write(d, off, size, *val);
    return 0;                                /* 非 0：按空总线处理 */
}

struct mem_range r = { .name = "mydev", .flags = MEM_F_RW,
                       .handler = mydev_access, .arg1 = d,
                       .base = d->base, .size = 0x200 };
register_mem(&r);                            /* -EEXIST：与已有设备重叠 */
```

```mermaid
sequenceDiagram
    participant L as dm_run
    participant E as dm_emulate_mmio
    participant M as emulate_mem
    participant D as 设备 handler
    L->>E: 请求（slot, dir, addr, size, value）
    E->>M: 查表
    alt 整段落在某个区间
        M->>D: handler(ctx, vcpu=slot, MEM_F_READ/WRITE, addr, size, &val, arg1, arg2)
        D-->>M: 0
        M-->>E: 0（读：value 已写回）
    else 未命中 / 设备失败
        M-->>E: -ESRCH / 错误
        E->>E: 读全 1、写丢弃，前 16 次打日志
    end
    E-->>L: 交还 HSM
```

## 怎么排查

- 设备收不到访问：`register_mem` 的返回值（`-EEXIST` 重叠、`-ENOSPC` 表满 32 项）；访问是否跨了区间末尾
  （跨界一律未命中，比 ACRN 严格）。
- 日志里只有 16 行 unhandled，后面没了：限速，计数仍在 `stopped` 行里。

## 为什么这样做

- 接口照 ACRN，字段顺序也照（评审 M1）：ADR-0024 打算以后 vendor ACRN 的设备代码，它们都写
  `mr.flags = MEM_F_RW`。
- 整段落在区间内才分发：ACRN 只看起始地址，跨界访问会让设备处理自己区间外的偏移。
- 线性表 32 项、不加锁：单线程、设备少；`ponytail:` 写明何时换 ACRN 的 RB 树、何时加读写锁。
