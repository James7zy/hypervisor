# virtio-net 的 DM 路径支持 MRG_RXBUF

日期：2026-12-15｜Jira：HV-69（ARM，QEMU；x86 DM 有 virtio-net 时一并适用）｜时间盒：1 天

## 为什么

DM 路径（不走 vhost）的 virtio-net 目前不提供 `VIRTIO_NET_F_MRG_RXBUF`。

- **缓冲**：协商了 GUEST_TSO 时，Linux 只能为每个接收缓冲准备一个约 64 KB 的 big-packet（19 个描述符；有了 INDIRECT 之后是 1 个间接描述符）。小帧照样占掉一整个 big-packet。
- **队列深度**：当初为了容纳这些描述符链，从 64 提到了 256。
- **头部**：`rx_hdr()` 里的 `num_buffers` 恒为 1。

vhost 模式已经跟随 vhost 的 caps 提供 MRG_RXBUF。本片只改 DM 路径。

## 做

1. **提供特性位**：DM 路径的 virtio-net 提供 `MRG_RXBUF`。协商之后：
    - 头部是 12 字节的 `virtio_net_hdr_mrg_rxbuf`。virtio 1.x 下头部本来就是 12 字节，所以长度不变。
    - 一帧可以分散写进多个接收缓冲，每个缓冲各自 `vq_relchain`。第一个缓冲头部里的 `num_buffers` 写实际用掉的缓冲数。
    - 一批写完之后，统一 `vq_endchains`。
2. **可用缓冲不够装下整帧时**：把已经取出的链退回去（`vq_retchain` 或等价做法）。这一帧不丢，等 driver 补够缓冲后再收。不能写出半帧。
3. **零拷贝**：接收零拷贝的做法保持不变：tap 的头读进 DM 自己的副本，帧直接读进 guest 缓冲。跨缓冲时改用 readv，传入多个 guest iovec；前面的头部仍由 DM 填写。
4. **未协商时**：行为不变。

## 不做

- packed ring。
- 发送方向不改：MRG_RXBUF 只影响接收。
- 队列深度：看测量结果再决定，本片不改。
- 其他设备。

## 验收

1. **host 测试（RED 先写）**：
    - 帧放在一个缓冲里，`num_buffers=1`。
    - 帧跨 2 个和 3 个缓冲，`num_buffers` 正确、数据正确。
    - 缓冲不够时整帧退回，不写出半帧，之后补缓冲能收到这一帧。
    - 与 EVENT_IDX 和 INDIRECT 组合使用。
    - 未协商时行为不变。
    - vhost 模式不受影响。
2. **Linux 门禁**：
    - 协商打印加上 mrg_rxbuf，或者另起一行。门禁断言 DM 路径的 net 协商到了 MRG_RXBUF。
    - ping 和已有的数据检查都要通过。
3. **测量**：用 `docs/reports/2026-12-14-virtio-net-rx-offload.md` 里同一套 D 上的吞吐 bench，交替跑改前和改后，对比接收和发送的 MB/s。结论写进报告，作为以后是否降低队列深度的依据。
4. **全量门禁**：另加 svm 和 vmx 下的 `test-x86-dm`。两份 gate 镜像都重新 pin。

## 模式

复用现有的 `rx_hdr()`、零拷贝接收路径，以及 vendored 的 `vq_getchain`/`vq_retchain`/`vq_relchain`。不新增结构。

## RED 之后补定

测试提交为 45fcdac8，只改 virtio_net_test（316 → 487 条断言）和 Linux 门禁。

- **打印**：`net_features()` 在 FEATURES_OK 时单独打一行 `virtio-net: mrg_rxbuf N`。
    - Linux 门禁断言 dm2 和 vhost 那一轮（dm5）都是 `{"virtio-net: mrg_rxbuf 1"}`。
    - x86 DM 门禁没有 virtio-net，所以不加。
- **退还**：用掉的缓冲按环序 `vq_relchain`；取了没用上的按"后取先还"逐个 `vq_retchain`；每批一次 `vq_endchains`。vendored 代码不改。
- **readv 布局**：`in[0]` 是 DM 自己的 12 字节头；之后依次是各缓冲的 guest iovec，第一个缓冲跳过前 12 字节。读完把头写回第一个缓冲，`num_buffers` 填实际用掉的缓冲数。
- **"缓冲不够装下整帧"怎么判断**：tun 在读之前不告诉帧长。原型的做法是：可用空间要够装下 tap 可能给的最长帧（12+1518，开了 GUEST_TSO 时是 12+65550）才读；不够就把已取的链全部退回，并关掉 tap 监听，等 driver 补缓冲时的 kick 重新打开。
    - 测试不依赖这条规则，换成按帧长判断的设计也能通过。
- **原型的性能问题（决定性）**：在 D 上各跑一次，原型的接收是 42.1 MB/s，基线是 72.7 MB/s。
    - 可能的原因：Linux 的 mergeable 缓冲约 1.5 KB，凑够 64 KB 要取约 43 条链，每帧又把大部分退回去。
- **决定（架构师）**：MRG_RXBUF 能否合入，看接收吞吐。
    - **合入条件**：在 D 上交替跑 base/mrg 至少各 2 次，mrg 的接收不低于基线超出波动范围，发送和 RTT 也不变差。
    - GREEN 至少比较两种做法，挑快的那个：
        - (a) 零拷贝，同一次 `receive()` 里多余的链留给下一帧用，不每帧退回；
        - (b) 先读进 DM 自己的 64 KB 缓冲，知道帧长后，只取够用的 guest 缓冲拷进去（QEMU 的 tap 后端就是这么做的）。
    - 两种都达不到合入条件时，本片不合入 feat；测试和测量结论写进报告，DM 路径的 MRG_RXBUF 记为"测过，TCG 下不划算"。

## 结果（2026-12-15）：两种做法都没达到合入条件，feat 不合入

在 D 上交替跑，每次传 16 MB，每轮只起一个 QEMU；每次 mrg 运行都确认协商到了 `mrg_rxbuf 1`。

| 方案 | 接收 MB/s（各次） | 中位数 |
| --- | --- | --- |
| 基线 | 66.67 / 64.00 / 66.67（base4 为 34.78，宿主机离群，已剔除） | 66.67 |
| (a) 零拷贝，留链给下一帧 | 48.48 / 64.00 / 61.54 / 59.26 | 60.4 |
| (b) 先读进 DM 的缓冲再拷贝 | 44.44 / 47.06 | — |

- **为什么不合入**：(a) 四次里有三次低于基线的范围（中位数约低 9%）；(b) 约低 30%。发送和 RTT 两边噪声都大。按上面的合入条件，两种都不合入。
- **(a) 为什么更接近**：每条链在一次 `receive()` 里只解析一次。(b) 每一帧都要在 Service VM 的 DM 里整帧拷贝一遍，在 TCG 下要花模拟周期。
- **推测的原因**：剩下的差距主要在 guest 一侧。mergeable 缓冲让每帧要补充和完成的缓冲多得多，而 TCG 下 guest 的 CPU 本来就是瓶颈。这一点没有 profile。
- **测量的弱点**：bench 计时精度只有 0.01 s，a2–a4 与基线只差 0 到 3 个刻度（a1 差 9 个）。要定论，得用更大的传输量重跑，这一条记为已知缺口。
- **留档**（都在 hv-artifacts/mrgrx/）：
    - 两个补丁：design-a.patch、design-b.patch；
    - 两份镜像：initramfs-a.cpio.gz、initramfs-b.cpio.gz；
    - RED 测试补丁：0001-*.patch（原提交 45fcdac8，没有 feat 就合入会让 develop 的 host-test 失败，所以不合入）；
    - (b) 与 RED 测试不兼容的 4 条断言：design-b-hosttest-fails.txt；
    - bench 脚本：d-bench.sh。
- **结论**：DM 路径的 MRG_RXBUF 已测过，在 TCG 下不划算。gate 镜像不变，develop 只加 docs。
