# 将已适配的 ACRN Virtio 实现直接纳入 Device Model

> **Status:** Accepted（2026-12-23）。仅修订 [ADR-0024](0024-device-model-reuse-acrn-contract.md) 第 2 条和 [ADR-0031](0031-repository-license.md) 第 5 条中的源码存放位置。

原来的 `third_party/acrn/devicemodel/` 只有三个源文件。它们已使用本项目的内存映射、队列校验和同步通知接口，并不是独立构建的上游副本。按来源分目录让同一个模块的实现散落在两处。

**决策：** 按职责把 split ring 放在 `devicemodel/core/virtio_vq.c`，随机数和 I²C 后端放在 `devicemodel/hw/`。直接编译这些文件，移除旧目录。

```mermaid
flowchart LR
    R["hw/virtio_rnd.c"] --> Q["core/virtio_vq.c"]
    I["hw/virtio_i2c.c"] --> Q
    Q --> M["DM 的 Guest 内存映射"]
```

## 备选与影响

沿用现有 `virtio_attach` 和设备回调，不再增加 Adapter，也不保留两份源码或兼容链接。来源由文件头与根目录 `NOTICE` 记录，不依赖路径。保留 ACRN 上游文件名、提交 `14d244b99`、原版权及许可：队列和随机数实现是 BSD-2-Clause，I²C 是 BSD-3-Clause。二进制分发义务不变。
