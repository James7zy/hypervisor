# DM-014/ARM：guest 设备树从 Service VM 的设备树派生

**状态**：实现完成、自测通过，待关卡②（架构师）。关卡①按委托由作者对照 ADR-0039 自审，决定写在下文。
**Linear**：H-224（父票 DM-014）。**架构覆盖**：ARM（qemu_virt）。x86 的平台描述是 ACPI，已由 DM-014/AMD（H-265）完成，不在本票。
**时间盒**：1 天（12-03）。到期没做完的部分记成已知缺口。
**风险**：R1（DM，用户态）。涉及隔离的一点——Service VM 独有的节点不能漏给 VM2——由 host 测试与 Linux gate 双向守住。

## 现状（`git grep -n fdt` 核实）

- `devicemodel/arch/arm64/fdt.c`（ADR-0039，DM-004/ARM）是只写的 FDT Builder。`guest_fdt_build` 按布局表 `guest_layout.h` 写出整棵树：
  `chosen`、`memory`、`psci`、`cpus`、`timer`、`pl011`、`virtio_mmio@…`（DM-005/ARM，按线表位图）、`apb-clk`、GICv3。
- 其中 psci（`arm,psci-1.0`/`0.2`、`hvc`）、cpu 的 `compatible`（`arm,cortex-a72`）、timer 的四个 PPI 与标志 `0xf08`、GIC 的
  `compatible` 都是**写死的字面量**，内容照抄 `guest/qemu_virt.dts`。
- DM 不读任何宿主设备树。ADR-0039 规则 3 的 `ponytail:` 写明“只写不读；需要读或改设备树时再评估 libfdt”。
- 调用方两处，都在 `arch/arm64/launch.c`：`launch_test`（`--launch-test` 的最小 guest）与 `guest_load`（`--kernel` 启动 Linux，
  复位后重新装载也走它）。x86 DM 不编译 `fdt.c`。
- 验证：`guest_fdt_test` 查头部与边界；`guest_fdt_compare.py` 用 `dtc` 把 DM 的树与 `qemu_virt.dts`（`HV_VM=2`）逐节点比较，
  `--virtio` 比较 virtio 节点；Linux gate 里 VM2 进 shell。

所以票面上“加 virtio-mmio、GIC、timer、memory 节点”已经有了，缺的是**从宿主树派生并裁剪**这一半。本票只做这一半。

## 决定

### D1 宿主树 = Service VM 自己的 `/sys/firmware/fdt`

DM 跑在 Service VM 里，能看到的“宿主”就是 hypervisor 交给 VM0 的那棵树：`/sys/firmware/fdt` 是内核启动时拿到的原始 blob
（`CONFIG_OF_EARLY_FLATTREE`，`of_fdt_raw_init`，只有 root 可读；DM 以 root 运行）。不用 `/proc/device-tree`：它是展开后的
目录树，要逐个文件读，还丢了 blob 的顺序。

每次 `guest_load` / `launch_test` 都重新读一次（最大 2 MB，静态缓冲），读不到或超长就打印一行、VM 不启动。
**不保留静态模板作后备**：两条路径会让 QEMU 阶段永远走不到派生路径，票面要求 RK3588 阶段必须用派生，那就从现在起只有这一条。

### D2 白名单：guest 从宿主取什么

| guest 节点 | 从宿主取 | DM 自己写 | 理由 |
|---|---|---|---|
| `psci` | 含 `arm,psci-` 前缀（0.2 及以上）的节点的 `compatible` | `method = "hvc"` | PSCI 由 hypervisor 实现；guest 的 smc 被应答 NOT_SUPPORTED（ADR-0017），所以宿主固件用 smc 也不能照抄。PSCI 0.1 的函数号属性不取 |
| `cpus` | 第一个 `device_type = "cpu"` 子节点的 `compatible` | 每个 vCPU 一个 `cpu@i`，`reg = i`（VMPIDR Aff0），`enable-method = "psci"` | vCPU 数与编号是 hypervisor 的；`cpu-map`、`phandle`、缓存与调频引用都不取 |
| `timer` | 含 `arm,armv8-timer` 的节点的 `compatible`、`interrupts`、`always-on` | — | PPI 号与触发标志是板子的：vtimer 就是物理 PPI 注入进来 |
| GIC | 根 `interrupt-parent` 指向的节点：名字；其余只用来核对（D3） | `compatible = "arm,gic-v3"`、`#interrupt-cells`、cells、`ranges`、`interrupt-controller`、`reg`（GICD + vCPU 数个 GICR）、`phandle = 1` | vGIC 是 hypervisor 模拟的 GICv3：宿主 GIC 的厂商 `compatible`、ITS 子节点、GICC/GICH/GICV 帧、维护中断都不该给 guest |

其余宿主节点一律不进 guest：`hsm`（带 VM1 的 peer-RAM 窗口，Service VM 独有）、宿主的 `memory`、`chosen`（含 `kaslr-seed`、
`rng-seed`）、`pcie`、ITS、`pl061`、`flash`、`fw-cfg`、宿主自己的 32 个 `virtio_mmio@a…`、`pmu`、`aliases` 等。
`chosen`、`memory`、`pl011`（hypervisor 的 vuart）+ `apb-clk`、`virtio_mmio@b…`（DM 的设备）仍由布局表生成，节点顺序不变。

宿主节点按内容找，不按名字：psci、timer 看 `compatible`，GIC 看根的 `interrupt-parent`，只有 `cpus` 按名字（规范规定的名字）。

### D3 取来的内容先核对，与 hypervisor 不符就拒绝

`guest_fdt_build` 在写任何东西之前检查宿主树，任一不满足就返回 0（调用方打印一行，VM 不启动）：

- 头部：魔数、`version ≥ 17`、`totalsize ≤` 读到的长度、结构块与字符串块都在 `totalsize` 之内；
- 遍历：每个 token、节点名、属性值都在结构块内，属性名在字符串块内（不读越界，畸形树被拒绝）；
- 根 `#address-cells` / `#size-cells` 都是 2（GIC `reg` 按两格读，也是布局的写法）；
- 四类节点都在；timer 有 `interrupts`（格数由下一条的 `#interrupt-cells = 3` 保证与宿主自身一致）；
- GIC 是 `arm,gic-v3`、`#interrupt-cells = 3`，GICD、GICR 基址等于布局（也就是 hypervisor 的 `board.h`，`stage2_build_test`
  已对照）。宿主树与 hypervisor 的 vGIC 位置不一致说明配置错了，不能拿任何一边去“修”另一边。

`phandle` 统一重写：GIC 为 1、`apb-clk` 为 2，与 DTS 编出来的一致；取来的节点不带 `phandle` 与 `interrupt-parent`，
继承根的 `interrupt-parent = 1`。这样 QEMU 自己的 `0x8005` 一类 phandle 不会与 DM 的 `apb-clk` 冲突。

### D4 不引入 libfdt

读取只需要“在结构块里找节点、找属性、跳过子树”：`fdt.c` 增加约 150 行（`host_open`、`next`、`host_prop`、`host_child`、
`host_find`）。ADR-0039 当时否决 libfdt 的理由（工具链 sysroot 没有；约 2000 行 vendored 代码）仍然成立。
`ponytail:` 注释改为：要**原地编辑**一棵树（直通设备节点、用户给的 DTB 覆盖）时再评估 libfdt。

### D5 GoF 对照

- 沿用 **Builder**（ADR-0039）：`guest_fdt_build` 仍是唯一的 Director；派生只是让几个 `prop` 的值来自宿主（`copy()`）。
- 读取器是一个只前进的游标（`next`），不算 **Iterator** 模式的新结构：没有为它定义接口或多个实现。
- 放弃 **Prototype**（复制整棵宿主树再删节点、改属性）：需要原地删改 FDT，等于要 libfdt 的 `fdt_del_node`/`fdt_setprop`，
  而白名单只取四个节点，生成比删改简单，也天然是“默认不给”。
- 放弃按节点类型的 **Strategy** 表（每类节点一个“派生函数”）：四类节点的差别只是取哪几个属性，写成表反而更难读。

### D6 RK3588 阶段的已知缺口（`ponytail:` 注释）

- **异构 CPU**：每个 vCPU 都取 Service VM 第一个 CPU 的 `compatible`。RK3588 是 A55 + A76，vCPU 的 `compatible` 应跟它所在的
  pCPU，需要 DM 拿到 `vm_configs[2]` 的亲和（VM 查询带出）后再改。
- **4 格 GIC**：RK3588 的 GIC 用 `#interrupt-cells = <4>`（PMU 的 `ppi-partitions`）。现在直接拒绝；到时要么把宿主 timer 的
  4 格中断转成 3 格，要么 DM 自己的节点也写 4 格。
- 宿主的 `chosen`、`aliases` 不取，guest 的 `stdout-path` 仍指向布局里的 vuart。

## 时序

```mermaid
sequenceDiagram
    participant DM as hyper-dm（VM0）
    participant K as VM0 内核（/sys/firmware/fdt）
    participant B as guest_fdt_build
    participant G as VM2
    DM->>K: open + read（≤ 2 MB）
    K-->>DM: VM0 的原始 DTB
    DM->>B: guest_dt{RAM, bootargs, initrd, virtio 位图, host}
    B->>B: host_open：头部与块边界
    B->>B: host_find：psci / cpus / timer / GIC，核对 GICD/GICR = 布局
    alt 宿主树不可用
        B-->>DM: 0
        DM-->>DM: 打印一行，不启动
    else
        B->>B: 写 chosen、memory（布局）
        B->>B: psci、cpus、timer、GIC 取宿主属性（copy），其余生成
        B->>B: pl011、virtio_mmio、apb-clk（布局 / DM 设备）
        B-->>DM: DTB 写在 RAM + 0x200_0000
        DM->>G: vm_run（x0 = DTB）
    end
```

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/arch/arm64/fdt.c` | 只读遍历器、`host_find`、`copy`；psci / cpu / timer 的写死值换成宿主属性，GIC 节点名取宿主的 |
| `devicemodel/arch/arm64/guest_layout.h` | `struct guest_dt` 加 `host` / `host_len` |
| `devicemodel/arch/arm64/launch.c` | `guest_dtb()`：读 `/sys/firmware/fdt` 并建树；两个调用方共用，失败各打印一行 |
| `tests/host/guest_fdt_test.c` | 输入两棵宿主树；不动点、QEMU 原始树、18 种被拒的宿主树 |
| `tests/host/qemu_virt_host.dts`（新） | QEMU 9.2.4 `virt` 的原始树（`dumpdtb`，`-cpu cortex-a53`） |
| `tests/host/guest_fdt_compare.py` | `--host` 模式 |
| `Makefile` | `guest-ref-vm0.dtb`、`qemu-virt-host.dtb` 与新的测试参数 |
| `tests/run_linux_xvm_test.py` | VM0 有 `hsm`；VM2 的顶层节点恰好是派生 + DM 的 11 个 |
| `tests/linux-gate.sha256` | 第 2 行：换了 `/hyper-dm` 的 initramfs |

## 不做

- x86 ACPI（DM-014/AMD 已完成）。
- 直通设备节点、用户提供的 DTB 覆盖（要原地编辑 → libfdt，见 D4）。
- D6 的三条 RK3588 缺口。
- 静态模板后备路径（D1）。

## 验证

- **host**（`make host-test`）：
  - `guest_fdt_test`：以 Service VM 的树（`qemu_virt.dts`，`HV_VM=0`）为宿主建树；DM 自己的输出当宿主再建一次，逐字节相同（不动点）；
    以 QEMU 原始树为宿主也能建；以下宿主树全部被拒：
    - 空指针、长度比 `totalsize` 少 1、魔数错、结构块或字符串块越过 `totalsize`、根节点名结束在结构块末尾（对齐后越界）；
    - 属性名偏移越过字符串块、属性长度越过结构块；
    - 没有 PSCI 0.2+、没有 armv8 timer、没有 `device_type = "cpu"`、timer 没有 `interrupts`、GIC 不是 v3、GICD 或 GICR 不在布局地址、
      `interrupt-parent` 不指向 GIC、`#interrupt-cells = 4`、根 `#size-cells = 1`。
  - `guest_fdt_compare.py`：从 Service VM 的树派生出的树与 `HV_VM=2` 的 DTS 逐节点相同（与改动前同一条检查）；
    `--host`：从 QEMU 原始树派生出的树恰好有 8 个顶层节点，psci 的 `compatible`、timer 的全部属性、cpu 的 `compatible`、
    GIC 的名字都等于宿主的，`method = "hvc"`，GIC 的 `compatible` 是 `arm,gic-v3`，GIC 下没有 ITS，`cpus` 下只有 `cpu@0`、`cpu@1`。
- **Linux gate**（`make test-linux`，私有 initramfs）：VM0 的 `/proc/device-tree` 有 `hsm`；DM 从 `/sys/firmware/fdt` 派生的树
  让 VM2 进 shell、两个 CPU、128 MB、三个 virtio 设备照常工作；VM2 的顶层节点恰好是
  `apb-clk chosen cpus interrupt-controller@8000000 memory@40000000 pl011@9000000 psci timer virtio_mmio@b000000/200/400`。
- **`make test`**：DM 不在其中，作为回归跑一遍。`test-x86-dm` / `test-x86`：x86 DM 不编译 `fdt.c`、`launch.c` 的 arm64 半边，
  不受影响，不跑。
- **一次性检查**（不进 gate）：ASan + UBSan 下对两棵宿主树各做 20 万次随机翻位 / 截断，`guest_fdt_build` 无越界、无未定义行为。
- **变异**：见“结果”。

## initramfs（合入后架构师执行）

DM 二进制变了，按 linux-gate devlog 的“只换 `/hyper-dm`”办法重打 initramfs，只更新 `tests/linux-gate.sha256` 第 2 行。
本分支的镜像在 worktree 的 `build/gate/initramfs.cpio.gz`，基于当时的 `/tmp/initramfs.cpio.gz`（`808c4028…`）只换了 `/hyper-dm`。
合入后装到共享位置（先确认 `/tmp` 上的仍是 `808c4028…`，即没有别的票已经换过；换过就以合入后的 `make dm` 重做一遍）：

```sh
sha256sum /tmp/initramfs.cpio.gz        # 期望 808c40286715985cffa5f7f195e28667f325f802c9be1b6baba93bb4dbe8d568
cp .claude/worktrees/arm-guest-fdt/build/gate/initramfs.cpio.gz /tmp/initramfs.cpio.gz
sed -n 2p tests/linux-gate.sha256 | sha256sum -c -   # 29ef030fb71283a61b46f3f5221d4a42b912a2b71790de91b9ddf79da4a9b4db
```

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 退出码 0；`guest_fdt PASS (54 assertions)`，`guest_fdt_compare PASS (6 shared nodes)`，`--virtio PASS (2 nodes)`，`--host PASS (49 host nodes, 8 guest nodes)` |
| `make test`（4 项静态检查 + QEMU 场景） | 退出码 0（`ALL PASS`）；唯一的 `FAIL:` 行是 pause-fault 故意的负面预言 |
| `make test-linux LINUX_INITRD=…/build/gate/initramfs.cpio.gz` | 退出码 0（`Linux XVM PASS`）；`DM-014/ARM: VM2's device tree from the Service VM's: apb-clk chosen cpus interrupt-controller@8000000 memory@40000000 pl011@9000000 psci timer virtio_mmio@b000000 virtio_mmio@b000200 virtio_mmio@b000400; hsm only in VM0`；`--launch-test` 两轮照常，`found our 1612-byte device tree at x0 = 0x42000000` |
| ASan + UBSan 随机变异（一次性） | 两棵宿主树各 20 万次：无报错 |
| `test-x86-dm` / `test-x86` | 未跑：x86 DM 不编译本票改动的任何文件 |

**变异**（每个都在 `fdt.c` 的副本上做，host 测试或 gate 判定后恢复）：

| 变异 | 结果 |
|---|---|
| 去掉 GICD 基址核对 / 去掉 GICR 基址核对 | 被抓（`guest_fdt_test`） |
| psci 的 `method` 照抄宿主（QEMU 原始树是 `smc`） | 被抓（`--host`） |
| timer PPI、cpu `compatible`、GIC 节点名改回写死值 | 各自被抓（`--host`） |
| 去掉 gic-v3 / `#interrupt-cells = 3` / 根 cells / 缺节点 / timer `interrupts` 的核对 | 各自被抓（`guest_fdt_test`） |
| GIC 改按 `compatible` 找、不按 `interrupt-parent` | 被抓 |
| PSCI 前缀放宽成 `arm,psci`（接受 0.1） | 被抓 |
| 去掉魔数、`totalsize`、结构块、最终偏移的边界检查 | 各自被抓（`guest_fdt_test` 失败） |
| 去掉字符串块边界、属性名偏移检查 | 被抓（测试进程段错误，退出码 139） |
| gate：DM 多写一个 `hsm` 节点（模拟泄漏） | 被抓：`make test-linux` 退出码 2，`AssertionError` 列出多出的 `hsm` |

共 20 个变异全部被抓。过程中先有 4 个存活，处理如下（都已反映在上文的决定里）：

- GICR 基址核对：补了测试。
- GIC `compatible` 改回生成：它与宿主取值没有区别，而且厂商的 `compatible` 本来就不该给模拟的 vGIC。
- timer 的“3 格整数倍”核对：删掉，只保留“有 `interrupts`”，格数由 `#interrupt-cells = 3` 保证。
- 属性长度的单独边界检查：删掉，它与最后的偏移边界检查等价。

**已知缺口**：D6 的三条（异构 CPU 的 `compatible`、4 格 GIC、宿主 `chosen` 不取）；没有在真板上跑过。
