# DM：一个 VM 可以有两块盘、两张网卡

- 状态：**设计评审有条件通过，C1–C5 已并入**。片 A（两块盘）已实现，结果见第 9 节；片 B（两张网卡）未开工。日期 2026-12-30
- 基线：develop `5c56d7d0`，dmvm3 已合入（设计时用 `185c06fb` 加它的原型 `cand.diff`，第 2.1 节）
- 风险：R2（两个后端从单例改为多实例；arm64 与 x86 共用）
- 证据：`hv-artifacts/rk3588-gates/dmmulti/arch/`（`disks.diff`，它拆成的 `disks-product.diff` 与 `disks-tests.diff`，叠在上面的 `nics.diff`；`exp.txt`、`host-test-proto.log`、`red-one-disk.log`）

证据等级：**H** = 在 host 上跑过；**R** = 读源码；**I** = 推断。第 1–8 节写于实现之前，没有 QEMU 或真机数据；片 A 的实测在第 9 节。

## 1. 缺口与结论

`hyper-dm` 每个 VM 只收一个 `--vblk`、一个 `--vnet`，第二个直接打印 usage（R）。系统盘加数据盘、管理网加业务网都做不到。根因是两个后端各有一个静态实例（`blk`、`net`），init 第二次回 EBUSY。

**结论：各两个，分两片，先盘后网卡。** 合在一起产品新增 256 行（原型），超过约 200 行的上限。

| 片 | 产品 新增/删除 | host 测试 新增/删除 | QEMU 脚本新增（估计，I） |
|---|---|---|---|
| A 两块盘（实际） | 165 / 133 | 331 / 44（其中 8 / 7 随产品提交） | 179 / 5 |
| B 两张网卡 | 112 / 90 | 109 / 45 | 约 65 |

删改行大多是 `blk.x` 改成 `d->x`、`net.x` 改成 `nic->x`。

**hypervisor、`hsm.ko`、公开 ABI 都不改。** 但 `hsm.ko` 的一个上限决定了数量，见第 3 节。

## 2. 范围

### 2.1 对 dmvm3 的假设

1. 网卡 MAC 末字节是 vmid，`virtio_net_init` 收到真实的 `ctx`。片 B 在这行上改。
2. VM3 与 VM2 用同一个 DM 程序，每个 VM 一个进程；HSM 的上限按 VM 计，互不影响。
3. dmvm3 的已知缺口“两个 DM 用同一个 `--vblk` 文件”还开着：片 A 顺带关掉（4.2 节）。

**次序：dmvm3 先合入，片 A 再开工。** 两者都改 `dm_fuzz_test.c`、`hyper-dm`、`linux-gate.sha256` 和 `current-architecture.md`。片 A 从合入后的 develop 重新开分支，两个 initramfs 从合入后的源码树重建，不在 dmvm3 之前做好的镜像上改。

若 dmvm3 合入时砍掉了 MAC 那个提交，片 A 不受影响，片 B 要先补上它。

### 2.2 不做

- 第三块盘、第三张网卡：没有需求，且超过 HSM 的上限。
- 只读盘、`serial=`、`mac=`、指定槽位等选项：没有人要。
- 一块盘多个 worker、多队列网卡、磁盘热插拔。
- 静态 VM 和实时 VM：仍然不给模拟设备。

## 3. 数量从哪里来

逐项查过每个 VM 的计数（R，除注明外）：

| 资源 | 上限 | 今天全部设备 | 加第二块盘 | 再加第二张网卡 | 处理 |
|---|---|---|---|---|---|
| **HSM ioeventfd**（`HSM_FD_PER_VM`），arm64 | 8 | 7：盘 1、网卡 2、随机数 1、vsock 3 | **8，正好满** | 10，超 | 见下 |
| 同上，x86（盘不用 eventfd） | 8 | 6 | 6 | 8，正好满 | 不改 |
| HSM irqfd | 8 | 4 | 5 | 6 | 不改 |
| DM 事件源 `DM_FD_SOURCES` | 21 | 21 | 23 | 27（vhost：两个 kick、两个 call） | 改常数 |
| x86 `VIRTIO_PCI_MAX_DEVS` | 8 | 8 | 9 | 10 | 改常数 |
| arm64 virtio-mmio 槽和线 | 32 | 8 | 9 | 10 | 不改 |
| MMIO 区间 `MEM_RANGES_MAX`，x86 每个 virtio 设备两个 BAR | 32 | 约 21（I） | 约 23 | 约 25 | 不改 |
| PCI 槽；x86 INTx 线 | 31；4 条共享 | — | — | — | 已支持共享；MSI-X 每设备自己一张表 |

所以盘是两块：再多一块，全部设备都给时就放不下。

**网卡两张时的限制**：arm64 上 `盘数 + 2 × 网卡数 + 随机数 + 3 × vsock` 不能超过 8。两张网卡加 vsock 时，盘和随机数只能再要一个。超出时 HSM 回 ENOSPC，DM 在 VM 启动之前退出，并指出是哪个设备（例如 `vsock 3: No space left on device`）。今天能用的命令行都不受影响。

把 `HSM_FD_PER_VM` 改成 16 就能去掉这个限制：一行，不动 ABI，但要改 `hsm.ko`。**已裁定：保持 8**，等有人真要这个组合再说。

## 4. 设计

### 4.1 实例化（两片相同）

virtio 核心早已把 `struct virtio_base *` 传给每个后端回调，而它是后端结构的第一个成员，所以直接取回实例，不加新接口。`disks[2]`、`nics[2]` 是静态数组，init 成功才计数；数组下标就是出现的次序。

| 状态 | 查到的情况 | 处理 |
|---|---|---|
| 盘的 worker、锁、代际、64 个请求槽、完成 eventfd | 都在 `blk` 里 | 随实例，每块盘一个线程 |
| 盘的 256 KiB bounce buffer | 单独一个静态数组 | **移进实例**：共用会把一块盘的数据写进另一块（变异能抓到） |
| 复位、停队列、NEEDS_RESET、“下一轮再服务” | 按 `base` 或按队列 | 不用改核心 |
| vhost | `struct vhost_dev` 已在网卡结构里 | 每张网卡自己打开 `/dev/vhost-net` |
| 退出、guest 重启 | `virtio_reset_all` 遍历所有设备 | 不改 |

不引入 GoF 模式：回调表（策略）已经有了，缺的只是第二个实例。放弃的做法：动态分配（数量固定为 2，多一条失败路径）；每块盘一个 DM 进程（一个 VM 只能有一个 io_req 消费者）。

```mermaid
flowchart LR
    M["main.c：--vblk A --vblk B"] --> D0["disks[0]：fd、worker、bounce、槽"]
    M --> D1["disks[1]：同样一套"]
    D0 --> V["virtio_attach"]
    D1 --> V
    V --> H["HSM：ioeventfd、irqfd"]
```

### 4.2 片 A：盘

- **一个文件只能是一块盘**：打开后 `flock(LOCK_EX | LOCK_NB)`，被占用就回 EBUSY，例如 `disk X: Device or resource busy`。`flock` 属于每次打开，所以同一个 DM 给两次同一个文件，和两个 DM 用同一个文件，都能挡住。文件系统不支持锁时照旧放行，不让原来能用的盘变得不能用。
  - **再用这块盘之前，先等旧 DM 退出。** 锁不随 `kill -9` 这个命令消失，要等进程真正结束、fd 关闭；命令返回时它可能还在。脚本里写 `kill -9 $pid; wait $pid`，不是子进程就等 `/proc/$pid` 消失。等到之后再 `--reclaim`、重新拉起。DM 自己不重试、不等待。
  - USB keeper 是 fork 出来的，但它一开始就关掉了全部继承的 fd（R）。
  - DM 卡在 D 状态时锁还在，新的 DM 会被拒。这是对的：旧的写可能还没落盘。
- **磁盘 ID**：第一块仍是 `hyper-vblk`，第二块是 `hyper-vblk1`。
- **次序**：控制台、盘、盘、网卡……第二块盘紧跟第一块，guest 里是 vda、vdb。只有给了第二块盘时，后面设备的槽位才顺延一位。

### 4.3 片 B：网卡

- **MAC**：第一张 `52:54:00:12:34:<vmid>`，与 dmvm3 相同；第二张 `52:54:00:12:35:<vmid>`。同一个 VM 的两张、不同 VM 的任意两张都不相同。
- 每张可以各自带 `,vhost`。

### 4.4 原有命令行与输出

单盘、单网卡时逐字不变：设备名、槽位、MAC、磁盘 ID、错误文本、退出时的计数行。变化只有：

| 输出 | 变化 |
|---|---|
| usage | `[--vblk DISK]...`、`[--vnet TAP[,vhost]]...` |
| 第三个 `--vblk` | 先打印 `dm: --vblk X: a VM takes 2 disks at most`，再打印 usage，rc 2（H；host 与 Q3a） |
| 第三个 `--vnet` | usage，rc 2，与今天的第二个一样（H） |
| 退出时 | 第二块盘多一行 `vdb reads …`；第二张网卡多一行 `net1 tx …` |
| `blk notify`、`net notify` 行 | 仍各一行，是所有同类设备之和，函数原本就是求和 |

唯一有意的行为变化：两个 DM 同时用一个盘文件，以前放行并写坏文件系统，现在拒绝。已裁定不需要用户决定：没有能正常工作的用法因此失效。

## 5. 测试

### 5.1 host

- **T-A1** `virtio_block_test` 的 `two_disks`。两块盘大小不同（128 和 8 个扇区）、内容不同，每一步都让一块盘停在文件操作里，另一块干活：
  1. 盘 0 停在写：盘 1 报自己的容量和 ID，写一扇区，越界写被拒且文件没有变大，然后停队列。放开后盘 0 的写完整落在自己的文件里。
  2. 盘 0 停在读，数据已进 bounce：盘 1 复位、重新起来，读一扇区并比对，FLUSH 按文件核对。放开后盘 0 读到的仍是自己的数据。
  3. 盘 1 的 64 个槽全占、第 65 个请求留在环上：盘 0 完成一个读不影响它；放开后 65 个都有应答。
  4. 计数各是各的。另查：文件被别人锁住、同一文件给两次、第三块盘，都回 EBUSY。
- **T-A2** `dm_fuzz_test`：第八个设备 `blk2`，随机输入交错打在两块盘上。生成器每次都等 worker 做完才继续（`worker_idle`），一次只有一个请求，所以**两个 worker 在这里从不重叠**；重叠只由 T-A1 和 Q2 覆盖。
- **T-A3** `dm_test`：事件源表的新上限。
- **T-B1** `virtio_net_test` 的 `two_nics`：MAC；各自的 tap 收发；各自协商的 offload；第二张复位时只停自己的 tap；第一张不受影响；计数。
- `main.c` 没有 host 测试；选项解析用 x86 的 DM 在 host 上直接跑过（H，`exp.txt`），正式覆盖在 5.2 节。

**提交次序与 RED。** `virtio_block_counts` 多了一个参数，事件源上限从 21 变 23；只有产品部分时，`virtio_block_test` 编译不过，`dm_test` 失败。因此：

| 提交 | 内容 |
|---|---|
| 产品 | 产品代码，加两处被迫的测试修改：`virtio_block_test.c` 三个调用（3/3 行）、`dm_test.c` 的上限（5/4 行）。单独检出时整套 `host-test` 通过（H） |
| test | 新用例：`two_disks` 和它的夹具、`dm_fuzz_test` 的 `blk2`，加 5.2 节的脚本 |

RED 不能是排在 GREEN 之前的提交：在旧接口上新用例只会编译失败，说明不了行为。RED 改用“完整的测试 + 上限改为 1”的构建，失败在“第二个 init 应成功”，日志是 `arch/red-one-disk.log`。正式开发时测试专家先照此跑出 RED，日志放进该片的 `red/`。片 B 同样处理，被迫的修改是 `virtio_net_test.c` 30/30 行（`virtio_net_counts` 的参数、tap 回调传回自己的 arg、删掉“第二张网卡回 EBUSY”那条）和 `dm_test.c` 的上限 27；这样拆开后整套 `host-test` 也通过（H）。

变异（H，原型）：盘 18 个（含上限 1）、事件源 1 个、网卡 7 个，**26 个全部被抓到**；片 A 的最终代码换成 38 个变异（盘 36、x86 设备数 1、事件源 1），也全部被抓到（第 9 节）；其中“worker 用盘 0 的”和“不加锁”以断言失败加超时结束。

原型：最终树整套 `make host-test` rc = 0；arm64 与 x86 的 DM 都能编译，0 警告。

| 片 | 变异 |
|---|---|
| A | 评审指出漏掉的五个：读用盘 0 的 fd；`fdatasync` 用盘 0 的 fd；容量按盘 0 查；读路径用盘 0 的 bounce（两种写法）；`stalled` 用盘 0 的（两种写法） |
| A | 上限 1；写用盘 0 的 fd；写路径 bounce 共用；复位、停队列、worker、完成回调、配置、计数落到盘 0；不加锁；ID 相同；事件源 22 |
| B | 上限 1；MAC 相同；收、发、offload 检查、计数落到网卡 0；复位关错 tap |

### 5.2 QEMU 验收

新命令行都是**单独的一次拉起**，不往原有拉起里加盘：加了会让后面设备的槽位顺延，原有断言就得改。行数是估计（I）。

Q1–Q3 放在 `run_linux_two_dm_test.py`，不放 `run_linux_xvm_test.py`：同时拉起两个 DM、等待和检查 VM 状态的函数都在前者里，两个脚本都由 `make test-linux` 运行。

| 号 | 片 | 脚本与目标 | 场景 | 通过条件 | 行 |
|---|---|---|---|---|---|
| Q1 | A | `run_linux_two_dm_test.py`，`make test-linux` | VM2：`--vcon --vblk A --vblk B --vnet tap0,vhost --vsock 3 --vrnd`；B 是 A 的副本再加 1 MB | 到 shell；vda、vdb 的容量和 serial 各对各的。正好用满 8 个 ioeventfd | 15 |
| Q2 | A | 同上，接 Q1 | 两块盘同时写不同的数据并读回，`reboot -f` 后再读 | md5 各自一致；Q3 结束时 `vda`、`vdb` 两行 errors 0，`blk notify io_req 0` | 15 |
| Q3a | A | 同上，VM2 还在运行 | 第二个 DM `--vmid 3`：先用 VM2 的盘 A；再给一个空闲文件和 VM2 的盘 B；再把一个空闲文件给两次，第二次用它的硬链接；最后给三个 `--vblk` | 前三次都报 `Device or resource busy`，rc 1；第三块盘报 `a VM takes 2 disks at most` 和 usage，rc 2；VM3 回到 EMPTY；VM2 照常读写 | 12 |
| Q3b | A | 同上，接 Q3a | `kill -9` VM2 的 DM，`wait`，`--reclaim`，用**同样两块盘**重新拉起 | 没有 busy；Q2 写的文件 md5 不变；`poweroff` 后 rc 0 | 15 |
| Q4 | A | `run_x86_dm_test.py`，`make test-x86-dm`，再加 `X86=vmx` 一次 | 两块盘，默认 MSI-X 一次、`--virtio-intx` 一次。x86 没有 VM3，不做 Q3a | 同 Q1、Q2 的容量、serial、md5 和计数（x86 没有 `blk notify` 行） | 33 |
| Q5 | B | `run_linux_xvm_test.py`，`make test-linux` | 两张网卡，一张普通、一张 vhost，两个 tap 两个子网 | 两边同时双向 ping；MAC 是 `…34:02` 和 `…35:02`；重启后再来一遍 | 30 |
| Q6 | B | 同上 | 两块盘、两张网卡、`--vrnd --vsock 3` | DM 在启动前退出，指出 vsock；VM2 仍是 EMPTY，随后正常命令行能启动 | 10 |
| Q7 | B | `run_x86_dm_test.py`，`make test-x86-dm`，再加 `X86=vmx` 一次 | 两张网卡 | 同 Q5 | 25 |
| Q8 | A、B | 上面两个目标，加 `run_x86_linux_test.py`（`make test-x86-linux`）、`run_linux_soak.py`（`make test-soak`） | 原有场景 | **断言一行不改**就通过：这是“原有命令行不变”的证据 | 0 |

不设性能门限：没有数据。Q2 记录单盘与双盘的吞吐，仅作记录。

## 6. 门禁与交付（每片各一遍）

1. `make host-test`、三项静态检查、`make dm`、`make dm-x86`，0 警告。`dm_fuzz_test` 加长跑：20 个种子，每个 200 万步。
2. D：`make test-linux` 两次、`make test-soak` 一次、`test-x86-dm` 的 svm 和 vmx 各一次、`test-x86-linux` 一次（它也用 `--vblk`）。hypervisor 没有改动，`make test` 一次即可。
3. RK3588：DM 拉起的 VM2 做 Q1、Q2（片 A）或 Q5（片 B）；板上没有的设备从命令行去掉并写明。
4. **两个 initramfs（arm64、x86）合入时都要换**，因为 `hyper-dm` 变了；更新两处 sha256，保留旧镜像。`hsm.ko` 和内核不变。
5. 提交：每片一个产品提交（带被迫的测试修改，5.1 节）、一个 test 提交、一个 doc 提交。`current-architecture.md` 改 virtio-blk、virtio-net、事件源表三行。

**时间盒**：片 A 一天，片 B 一天，都含上板。到期未完成的记为缺口。片 A 合入后片 B 才开工。

## 7. 停止条件

- 需要改 `hsm.ko`、hypervisor 或公开 ABI：停，交架构师。
- 原有场景的断言不改就过不了：说明改变了原有行为，停下找原因，不改断言。
- 某片产品新增超过 200 行：停，重新切分。
- 长跑随机测试在单盘上也能复现的缺陷：是旧缺陷，记为后续缺口，不追加进来。

## 8. 已知缺口

- G1 arm64 上两张网卡、vsock、盘、随机数不能都要（第 3 节）。
- G2 `flock` 只挡 DM 之间；Service VM 自己挂载这个文件时挡不住。
- G3 两块盘在 Service VM 上共用同一块底层存储时互相影响速度，没有测。
- G4 随机测试一次只跑一个请求，两块盘的 worker 从不重叠；也没有第二张网卡。vhost 的两张网卡只有 QEMU 场景覆盖。
- G5 第二块盘让后面设备的 PCI 槽位顺延：guest 里若按槽位命名网卡，加盘后名字会变。只影响新命令行。

## 9. 片 A 的结果（2026-12-30）

提交：产品 `8a737307`，测试 `d3e61d09`。hypervisor、`hsm.ko`、公开 ABI 没有改动。证据在 `hv-artifacts/rk3588-gates/dmmulti/green/`。

与原型的差别：第三个 `--vblk` 先报出是哪个文件、最多两块；其余是注释。8 个 ioeventfd 正好够两块盘加全部设备，所以片 A 没有能超过上限的选项组合；真的被 HSM 拒绝时，`virtio_block_init` 在创建 VM 之前失败，DM 退出（R）。

| 项 | 结果 |
|---|---|
| 每个提交单独检出 | 整套 `host-test`、静态检查、`make dm`、`make dm-x86`、arm64 与 x86 的 hypervisor 构建都是 rc 0、0 警告（`percommit/summary.txt`） |
| 变异 | 38 / 38 被抓到（`mutants.txt`） |
| `dm_fuzz_test` 加长 | 20 个种子，每个 200 万步，全部通过（`fuzz-long.txt`） |
| 镜像 | 只换 `hyper-dm`；同一提交构建两次哈希相同：arm64 `5476e75a`，x86 `38055147` |
| Q1–Q3（arm64） | 双 DM 脚本单独跑 3 次，`make test-linux` 1 次，全部通过；退出时 HSM 正好收回 8 个 ioeventfd |
| Q4（x86） | `make test-x86-dm`，SVM 和 VMX 各 1 次，MSI-X 与 INTx 都通过 |
| 上板脚本在 QEMU 上演练 | 见 `green/board/qemu-1.log`、`qemu-2.log` |
| RK3588（`board-run/run1.out`，2026-12-30，一次上电） | B1–B6 第一次就全部通过。每轮是 256 KB 写入、刷盘、读回比较：VM2 的 vda 单独 5.1 s 206 轮，两块盘同时 10.1 s 350 和 346 轮；VM2、VM3 四块盘同时，VM2 321 和 317 轮（10.1 s），VM3 549 和 544 轮（10.4 s）；四块盘都在读写时结束两个 DM，rc 0，错误 0，每个文件只有自己的数据 |
| 完整门禁（`d3e61d09`，`stack24/gate/sum`） | 15 个 QEMU 任务一次通过：`make test`、30 分钟长跑、`test-linux` 三遍、hsm-fuzz 两个种子、OP-TEE、`test-x86-dm` 与 `test-x86-linux`（svm、vmx、关掉 posted interrupts 的 vmx）；RK3588 通用验收通过；8 种 hypervisor 镜像与基线逐位相同 |
| 审查 | 独立审查 PASS，三个注释和文档问题已改；架构师关卡②有条件通过 |

D 上的双 DM 脚本和 `test-linux` 跑在 `603759ab` 上，x86 两次跑在 `d3e61d09` 上。两者只差注释，重建的 DM 和镜像哈希相同。

第一次演练在最后一步失败，原因在脚本：busybox 的 `grep` 在 QEMU 上扫一个盘文件要 4–5 s，16 次共 70 s，超过 60 s 时限（`green/board/old/qemu-diag.log` 逐次记了时间）。改成每个文件扫一遍。
