# HSM：每个 VM 一个 io_req 消费者

日期：2026-12-13 · 架构：通用（HSM 内核模块），在 ARM64 QEMU 上验证 · 范围：`guest/hsm/hsm_main.c`

- 来源：[ADR-0038](../../adr/0038-dm-launched-vm-ram-from-service-vm.md) 的已知缺口“io_req 消费者只有一个”；HSM-007（Jira HV-107）
- 风险：R2（Service VM 内核模块的并发与生命周期；hypervisor 与 ABI 不变）
- 时间盒：1 天
- 状态：已完成

## 背景与决定

HSM 只有一个 `struct hsm_consumer`。一个 DM `ATTACH` 了某个 VM 之后，别的 VM 的 `ATTACH` / `START` 一律 `EBUSY`。VM2 的 DM 运行期间，VM1 的 MMIO 转发（它的 virtio 控制台、测试设备）没人服务，VM1 的 vCPU 一直停在 `BLOCKED_IO`。ACRN 的模型是每个 post-launched VM 各有一个 DM 进程，这个限制挡住了它。

hypervisor 一侧本来就按 VM 分开：每个 VM 有自己的 io_req 页与槽位，upcall 是所有 VM 共用的一条线。所以只改 HSM。

决定（2026-12-13）：消费者按 vmid 成表（`consumers[HSM_IO_VMS]`，8 个，与 `vm_events`、memseg 的上限一致），uapi 不变。

## 设计

- `START` / `ATTACH` 按参数里的 vmid 取消费者；同一个 VM 已在运行时的规则不变：DM 死后留下的、已解除附着的消费者由同一 VM 的新 DM 接管，其余 `EBUSY`。
- `IO_REQ_WAIT`、`COMPLETE`、`poll`、`STOP` 不带 vmid，按 fd 找消费者：`ATTACH` 把消费者记在 `file->private_data`（`misc_open` 原来在这里放的是 misc 设备本身，用它区分“没附着过”）。
  - 一个 fd 同一时间只附着一个 VM（它附着的消费者还以它为 DM 时，再 `ATTACH` 别的 VM 回 `EBUSY`）；`STOP` 之后可以再附着。2026-12-26 补：这个检查以前不在共同的锁下，同一 fd 上两个 `ATTACH` 能都通过；现在在 `hsm_attach_lock` 下检查并认领（[HSM 随机测试](2026-12-26-hsm-ioctl-fuzz.md)的 L3）。
  - 没附着过的 fd：取一个运行中的消费者（`WAIT`/`COMPLETE`/`poll` 先取 DM 模式的，`STOP` 先取内核模式的），再没有就取空闲的。2026-12-26 补：~~`STOP` 找不到内核模式的就停 DM 模式的~~ 取到之后再查归属：DM 模式的消费者只能由附着它的 fd 停（它仍是 DM 或已脱离），否则 `EPERM`，见[HSM 随机测试](2026-12-26-hsm-ioctl-fuzz.md)的 M1 与“消费者归属”。没附着过的 fd 在只有一个消费者时，结果与原来相同：别的 fd 去 `COMPLETE` DM 持有的槽仍是 `EPERM`，没有消费者时 `WAIT` 仍是 `ENODEV`。
  - `shortcut:` `STOP` 不带 vmid，没附着过的 fd（hsm_test 的内核模式 `START` 与后来另一个进程的 `STOP`）停的是编号最小的那个；以后同时有两个这样的消费者时，给 `STOP` 加 vmid。
- 附着过的 fd 上，`WAIT`、`COMPLETE`、`poll`、`STOP` 只作用于它附着的那个消费者，`STOP` 之后也一样（2026-12-26 补：那个消费者被另一个 fd 接管之后，这个旧 fd 的 `STOP` 回 `EPERM`，见[HSM 随机测试](2026-12-26-hsm-ioctl-fuzz.md)）。与原来的一处差别：fd 附着 VM X、`STOP` 后，只有 VM Y 的消费者在运行时，它的 `STOP` 回 `EINVAL`（原来会停掉 Y），`WAIT` 回 `ENODEV`（原来是 `EPERM`）。没有调用方这样用。
- `release` 逐个检查全部消费者，按文件指针收回槽位、解除附着，与原来一样不依赖 `private_data`：同一个 fd 上两个线程同时 `ATTACH` 不同 VM 时，`private_data` 只记得其中一个。
- upcall 的 ISR 唤醒全部消费者，各自扫描自己的页；没在运行的消费者被唤醒也无事可做。中断号从消费者结构里移到模块全局（`hsm_irq`）。
- `RESET` / `DESTROY` 持目标 VM 自己的消费者锁检查（锁序仍是消费者锁 → `mem_lock`）。
- 卸载时逐个停下消费者；任何一个还欠着请求，就像原来一样保留页面和全部 memseg 后返回。
- 线程名改为 `hsm-io-req/<vmid>`。

设计模式：沿用现有的 `hsm_consumer` 结构，按 vmid 成表，与 `vm_events`、memseg 的做法一致；没有新增抽象。

## 验证

- Linux 门禁（`make test-linux`）新增一步：VM2 的 DM 拉起 VM2 并保持附着时，VM0 再起 `hsm_test 0 dm 16`（VM1 的用户态 DM），VM1 跑 `hsm_test 1 rtt 8`，16 个请求全部得到服务。
  - 旧的 hsm.ko（develop 的门禁镜像）上：VM1 的探测一直阻塞，门禁超时（TDD 的红）。
  - 新的 hsm.ko 上：整个 Linux 门禁通过。原有的 HSM 检查照旧通过：别的 fd 偷槽回 `EPERM`、DM 被 `kill -9` 后新 DM 接管持有的请求、有消费者时 `RESET`/`DESTROY` 回 `EBUSY`、事件 fd、内核模式的 `START`/`STOP`。
- 门禁 initramfs 只换 `hsm.ko`（按 [Linux 门禁镜像重建](../../devlog/2026-11-06-linux-gate-rebuild.md) 的步骤，`sort` + `gzip -9n` 重新打包），文件列表不变；`tests/linux-gate.sha256` 第二行改为新镜像。合入后才替换共享路径上的镜像。
- 没有做按变异重建的检查：每个变异都要重建模块和 initramfs、再跑一次 Linux 门禁。旧模块上的红已经覆盖“只有一个消费者”这个行为。
- 六项门禁在 033a8854 全部 rc=0（`test-linux` 用新镜像）。gate-② 审查 PASS（R2），三条 minor 已改：`release` 改为按指针检查全部消费者（m1）、本 spec 与 uapi 注释写明附着过的 fd 只作用于自己的消费者（m2）、`DESTROY` 的检查直接写出 vmid 上限（m3）；改后重建 `hsm.ko` 与镜像，重跑 Linux 门禁。第四条（测试里固定等 2 s）未改：与门禁里这个 DM 的其他步骤一致。

## 不做

- `STOP` 加 vmid（见上面的 `shortcut:`）。
- x86 Linux 门禁镜像里的 `hsm.ko` 没有重建：x86 的门禁只有一个 DM，旧模块的行为与新模块在单消费者时相同。下次重建 x86 镜像时带上。
- DM 重启后拿回 VM 的 RAM、lifeline 事件合并：ADR-0038 / ADR-0040 的其余已知缺口，不在本片。
- RK3588 未跑。
