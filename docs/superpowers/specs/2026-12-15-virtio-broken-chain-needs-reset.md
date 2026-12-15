# virtio：坏描述符链让设备进入 NEEDS_RESET，不再静默停住

日期：2026-12-15｜Jira：HV-69（ARM，QEMU；x86 DM 走同一份核心）｜时间盒：半天

## 为什么

`devicemodel/core/virtio.c` 的 `vq_has_descs()` 里有一条 shortcut，说的是：avail_event 只在环空时才写。设备循环遇到坏链（`vq_getchain` 返回 <0）就 break：
- avail_event 停在旧值，driver 可能永远不再 kick，这个队列就悄悄停住了；
- guest 看不到任何错误信号。

各设备对坏链的处理也不一致：
- blk 计 `errors++` 然后 break；
- net、console、input、gpio 直接 break；
- vendored 的 rnd 和 i2c 各有各的做法。

virtio 1.x 2.1.2：设备进入需要 reset 才能恢复的错误状态时，SHOULD 置上 DEVICE_NEEDS_RESET，并且在 DRIVER_OK 之后发一次配置变更通知。核心已经有 `virtio_needs_reset()`，vhost 启动失败时用的就是它。

## 做（候选，RED 审计后定）

1. 坏链统一调用 `virtio_needs_reset(vq->base)`，收在一处：优先放进 vendored `vq_getchain` 的错误出口。上一片已经在那里改过一个词，可以沿用这种"最小改动并注明"的办法。如果 RED 审计发现某些 -1 不该算设备错误，就改在调用方的共同处。
2. NEEDS_RESET 之后，设备停止服务队列，直到 reset：在 `queue_notify`（mmio/pci）里一并检查 NEEDS_RESET，或者等价的一处。这样坏链之后不会有半套状态继续运行。
3. shortcut 注释改写：环空时写 avail_event 的规则不变；坏链不再"悄悄停住"，而是显式进入 NEEDS_RESET。

## 不做

- driver 侧的恢复：Linux 6.12 对 NEEDS_RESET 只读状态，不会自动 reset。本片只保证设备给出明确的信号，并且不再继续运行半套状态。
- vhost 模式下内核检测到的坏链：由内核 vhost 自己处理。

## 验收

1. **host 测试（RED 先写）**：
    - 每个用户态设备的队列都喂一条坏链（例如越界的 desc 索引，或者在未协商 INDIRECT 时使用间接描述符）。断言：
        - 状态读回包含 NEEDS_RESET；
        - 发出了一次配置中断（ISR 的 config 位）；
        - 之后的通知不再被服务；
        - reset 之后恢复正常。
    - 正常链的行为不变。
    - 审计：`vq_getchain` 的每个 -1 出口，以及每个调用方对 n<0 / n==0 的处理，确认收口一处就够了。
2. **门禁**：全量关卡②。DM 换进两份 gate 镜像并重新 pin。正常 guest 不受影响。

## 模式

不新增结构，复用已有的 `virtio_needs_reset()`；它和 vhost 启动失败走的是同一条路径。

## RED 之后补定

RED 只改了 `tests/host/*`，覆盖 mmio、pci、blk、net、console、input、gpio、i2c、rnd 共 9 个测试文件。

- **审计**：`vq_getchain` 的 10 个 -1 出口（环或链越界、未协商就用 INDIRECT、间接表不合法、嵌套、环路、缓冲在 RAM 外、超过调用方的 iov 上限）全部算设备错误。
- **发现一个真 bug（本片一并修掉）**：
    - gpio 两个队列和 vendored 的 i2c，把 n<0 当成可以恢复的情况，直接 `vq_relchain(idx)`。
    - 头索引越界时，这会写出一个 id ≥ qsize 的 used 项。
    - 改为 `if (n < 1) break;`。
- **定案**：
    - **钩子**：在 vendored 文件里，把上游函数体改名为 `static vq_parsechain()`，再加一个新的 `vq_getchain()` 包住它，返回 <0 时调用 `virtio_needs_reset(vq->base)`。文件头的说明列表加一条。
    - **停止服务**：放在 `vq_has_descs` 里，NEEDS_RESET 之后返回 0。所有设备循环和 fd 路径（tap 收包、evdev）都经过它，所以 `queue_notify` 不用另外加门。
    - **shortcut 注释改写**：坏链之后 avail_event 停在旧值已经无关紧要，因为设备处于 NEEDS_RESET。
- **新 shortcut**：链长超过设备自己的 iov 上限也算错误（net 48、console 16、input 4、gpio 2、i2c 3、rnd 16）。
    - blk 公布了 `seg_max`，超过它就是 driver 违规；其余设备 Linux 不会超过。
    - 符合规范但不是 Linux 的 driver 可能超过；这种 driver 现在本来也得不到服务，NEEDS_RESET 只是让失败看得见。
    - 以后真有 driver 这样做，改法是加大 iov 数组。GREEN 要加上这条 `shortcut:` 注释。
- **不做**：NEEDS_RESET 之后，已经取走的请求照常完成（blk worker 的完成、gpio 已持有的缓冲）。
