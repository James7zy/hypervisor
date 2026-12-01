# DM-006/通用：virtio 核心

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-dm006-virtio-core.md)，设计见
> [spec](../superpowers/specs/2026-12-01-dm006-virtio-core-design.md)。

## 做了什么

- `devicemodel/include/virtio.h`、`core/virtio.c`：与传输层无关的 virtio 基座——状态、feature 协商、
  队列启用、`vq_interrupt`。
- `third_party/acrn/devicemodel/virtio_vq.c`：从 ACRN（`14d244b99`）vendor 的 split ring 处理
  （`vq_getchain` / `vq_retchain` / `vq_relchain` / `vq_endchains`），保留原许可头，登记进 `NOTICE`。
- `vmmapi` 增加 ACRN 同名的 `paddr_guest2host()`；静态 VM1 的 RAM 映射要等 H-246，现在返回 NULL。

## 怎么写一个后端（DM-007 会照这个写）

```c
struct vtcon {
    struct virtio_base base;          /* 必须是第一个成员 */
    struct virtio_vq_info vq[2];
};

static void vtcon_notify(void *dev, struct virtio_vq_info *vq)
{
    struct iovec iov[8];
    uint16_t idx;
    int n;

    while ((n = vq_getchain(vq, &idx, iov, 8, NULL)) > 0) {
        /* 处理 iov[0..n) */
        vq_relchain(vq, idx, /* 写回的字节数 */ 0);
    }
    vq_endchains(vq, 1);              /* 需要时经传输层给 guest 发中断 */
}

static struct virtio_ops vtcon_ops = { .name = "vtcon", .nvq = 2,
                                       .qnotify = vtcon_notify };
/* 传输层（DM-006/ARM）创建时：virtio_linkup(&c->base, &vtcon_ops, &mmio_tr, ctx, c->vq); */
```

## 为什么这样做

- 只 vendor ring 处理：ACRN 的 `virtio.c` 把核心和 PCI 传输写在一起，整文件搬过来会带进 PCI 能力表、
  BAR、MSI-X；ring 处理才是值得复用、最容易写错的部分。
- arm64 内存序：ACRN 跑在 x86（TSO）上，ring 代码没有屏障也对；arm64 上读 `avail->idx` 之后、发布
  `used->idx` 之前都要屏障，否则会读到旧描述符或让 guest 看到未写完的 used 元素。
- 传输层只给两个回调（发队列中断、配置变更）：后端和传输各自独立变化，x86 的 virtio-pci 以后只换传输层。
