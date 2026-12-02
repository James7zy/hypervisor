# DM-012/通用：DM 的 PCI 配置空间与 hostbridge 核心

**状态**：独立评审完成（gate ① 与 gate ② 合并，见文末），修改已并入。
**Linear**：H-223（父票 DM-012）。**时间盒**：一天。超出部分记为已知缺口，交给 DM-012/AMD（H-267）、DM-006/AMD（H-268）。

## 目标

DM 里有一套与架构无关的 PCI 设备模型：配置空间、BAR、hostbridge。virtio-pci（DM-006/AMD）和以后的直通都挂在它上面。guest 怎样访问配置空间（x86 的 CF8/CFC，ARM 的 ECAM）是各架构子票的事：它们调用 `emulate_pci_cfgrw`。

依据：ADR-0032 §6 定了 x86 走 virtio-pci 加 PCI 配置空间，于是 ADR-0024 §3 当时丢弃的 `hw/pci/hostbridge` 在 x86 上需要了。这里重写，不 vendor，所以 ADR-0024 §2 / §3 关于 vendor 的约定不变。

## 改动

| 位置 | 内容 |
|---|---|
| `devicemodel/include/pci_core.h` | ACRN `pci_core.h`（来自 bhyve）的源码级兼容子集：名字、成员名、回调签名相同，字段顺序和缺的成员见 D1：`struct pci_vdev`、`struct pci_vdev_ops`、`struct pcibar`、`PCIR_*` / `PCIM_*`、`pci_set_cfgdata*` / `pci_get_cfgdata*`、`pci_emul_alloc_bar`、`emulate_pci_cfgrw`、`init_pci`；另加 `pci_emul_add`（ACRN 靠命令行解析与链接段注册设备，这里由调用方直接加） |
| `devicemodel/core/pci_core.c` | 配置读写、BAR 的大小探测 / 移动 / 按命令寄存器解码、窗口分配、总线 0 的 32 个插槽 |
| `devicemodel/hw/hostbridge.c` | 主桥：vendor / device 0x1275:0x1275（ACRN 与 bhyve 用的 NetApp ID），class 06 / 00，header type 0 |
| `tests/host/pci_core_test.c`、`Makefile` | host 测试 93 项，进 `make host-test` |
| `NOTICE` | 记一笔：接口照 ACRN / bhyve 的 `pci_core.h`，实现是本工程自己的 |

## 结构

```mermaid
classDiagram
    class pci_vdev_ops {
        class_name
        vdev_init()
        vdev_cfgread()
        vdev_cfgwrite()
        vdev_barread()
        vdev_barwrite()
    }
    class pci_vdev {
        bus slot func name
        cfgdata[256]
        bar[6]
        arg
    }
    class pcibar {
        type size addr
        sizing decoded
    }
    class pci_core_c {
        emulate_pci_cfgrw()
        pci_emul_alloc_bar()
        pci_emul_add()
        init_pci()
        bar_access() mem_range 回调
    }
    class mem_c {
        register_mem()
        unregister_mem()
        emulate_mem()
    }
    pci_vdev --> pci_vdev_ops : dev_ops
    pci_vdev *-- pcibar
    pci_core_c --> pci_vdev : pci_slots[32]
    pci_core_c --> mem_c : BAR 解码 = 登记区间
    hostbridge ..> pci_vdev_ops : 一张 ops 表
```

```mermaid
sequenceDiagram
    participant A as 架构层（CF8/CFC 或 ECAM）
    participant C as pci_core.c
    participant D as 设备 ops
    participant M as mem.c 区间表
    A->>C: emulate_pci_cfgrw(写, BAR0, 0xFFFFFFFF)
    C-->>C: sizing：读回大小掩码，BAR 不动
    A->>C: emulate_pci_cfgrw(写, BAR0, 新地址)
    C->>M: unregister_mem(旧区间)
    C->>M: register_mem(新区间, bar_access)
    Note over M,D: guest 访问 BAR
    M->>C: bar_access(addr)
    C->>D: vdev_barread(baridx, addr - bar.addr)
```

## 决定

### D1 自己写一个小核心，名字照搬 ACRN

- ACRN 的 `hw/pci/core.c` 有 2762 行，和它的 mevent、inout、MSI / MSI-X、直通、GSI 共享、DSDT 生成缠在一起。vendor 进来要么拖进一大片用不到的代码，要么改得面目全非。
- 所以这里按 ACRN 的语义重写需要的部分（约 250 行）：
  - `pci_cfgrw` 的默认读写与“设备回调优先”；
  - `pci_emul_cmdsts_write` 的命令寄存器可写位（0x077F）和“解码位变化 → 登记 / 撤销 BAR”；
  - `update_bar_address` 与大小探测的 sizing 状态；
  - `pci_emul_alloc_bar` 的“按大小对齐、写进 BAR、打开解码”。
- 名字、成员名、回调签名与 ACRN 相同（ADR-0024 的做法）。用指定初始化器写的 ACRN 设备代码，只要它用到的成员都在，就能不改调用地登记。它不是完整的 ACRN 接口：
  - `pci_vdev_ops` 没有 `vdev_deinit`、`vdev_write_dsdt`、`vdev_phys_access`；
  - `struct pci_vdev` 的字段顺序不同，没有 ROM BAR（ACRN 是 `bar[PCI_BARMAX + 2]`）；
  - `init_pci` 多了窗口参数，`emulate_pci_cfgrw` 的值是 `uint32_t *`（ACRN 是 `int *`）。
- **DM-006/AMD 要从这个核心得到、而今天没有的东西**（ACRN `virtio.c` 的依赖，评审列出）：
  - capability：`pci_emul_add_capability` / `pci_emul_find_capability`、`prevcap` / `capend`、`PCIR_CAP_PTR`、`PCIY_VENDOR`，以及 capability 头的写保护（今天 0x40 起整段可写，guest 能改 capability ID 和 next 指针）；
  - INTx：`pci_lintr_request` / `assert` / `deassert`、INTPIN；
  - MSI / MSI-X：`pci_emul_add_msicap` 等，至少是桩，或者改掉 ACRN 里无条件调用它们的地方；
  - `vdev_deinit` 成员、`DEFINE_PCI_DEVTYPE`、`pcireg.h` 常量。
- 与 ACRN 不同的三处：
  1. **状态寄存器**的 bit 8、11–15 是写 1 清除。ACRN 把它们当只读（注释说“没有设备会置位”），票面验收要测写 1 清除，规范也是如此。
  2. **头部只读**：0x00–0x3F 里只有命令、状态、cache line、latency、中断线和 BAR 可写。ACRN 对其余头部字节直接写入，vendor ID 也能被改。0x40 起是设备自己的区域，照写。
  3. **`pcibar` 多一个 `decoded`**，记录这个 BAR 是否真的登记在区间表里。guest 把 BAR 移到别的区间上时，登记会失败；没有这个标记，之后撤销登记可能撤掉别人的同样大小的区间。

### D2 BAR 解码直接用 DM-010 的区间表

- 一个已解码的 BAR 就是 `mem.c` 里的一个区间，回调 `bar_access` 把地址换成 BAR 内偏移，交给设备的 `vdev_barread` / `vdev_barwrite`。
- 这是适配器：区间表的接口（`mem_func_t`）适配到 PCI 设备的 BAR 接口，与 ACRN 的 `register_bar` + `pci_emul_mem_handler` 相同：
  - 值按访问宽度截断（`bar_value`）；
  - 8 字节访问拆成两次 4 字节，先低后高。ACRN 的 virtio modern 读写只接受 1 / 2 / 4 字节，靠核心拆分。
- Linux 在解码打开的情况下探测 BAR 大小（写全 1）。这时 BAR 留在原处，寄存器读回大小掩码，等写回地址再移动，与 ACRN 的 `sizing` 相同。

### D3 范围：总线 0、功能 0、只有内存 BAR

- 不做的都写在 `pci_core.h` 的 `ponytail:` 注释里，每一项随第一个需要它的设备再加：
  - **I/O BAR**：DM-014/AMD 的 PCI0 没有 I/O 窗口，virtio-pci modern 只用内存 BAR。
  - **capability 链**：MSI-X 是 virtio-pci 的事，ACRN hostbridge 的 PCIe capability 在 CF8 下也看不到扩展空间。
  - **INTx 状态**：DM-006/AMD 用 `x86_boot_intx_gsi`。
  - **多功能、多总线、桥**。
- 64 位 BAR 支持：ACRN 的 virtio modern BAR 是 64 位的，地址放在 4 GB 以下的窗口里。
- 地址窗口由调用方给（`init_pci(ctx, base, limit)`），核心不认识任何架构的布局。x86 的窗口是 DM-004/AMD 的 `GUEST_PCI_MMIO`。
- 32 位 BAR 只放在 4 GB 以下；窗口在 4 GB 以上时只能分 64 位 BAR。
- BAR 最小 16 字节，不是 ACRN 的一页：整个 PCI 洞都被捕获转发，没有 BAR 被映射。第一个被映射的 BAR（直通、共享内存）出现时改成页（`ponytail:` 注释）。
- `pci_emul_alloc_bar` 在 BAR 登记进区间表失败时返回 `-EEXIST`：这是 DM 的配置错误，不让设备带着一个永远不解码的 BAR 跑起来。

### D4 本票不把核心链接进 `hyper-dm`

- 本票只交付核心和 host 测试，`DM_CORE_SRCS` 不变。DM-012/AMD 接 CF8/CFC、在插槽 0 加 hostbridge 时再把这两个文件加入构建。
- 理由：现在链进去只是死代码，却会改变两个 gate 镜像里的 DM 二进制，逼着重钉 arm64 和 x86 两个 initramfs。
- 两个 DM 交叉编译器（`aarch64-none-linux-gnu-gcc`、`x86_64-linux-gnu-gcc`）都用 DM 的 `-Wall -Wextra -Werror` 单独编译过这两个文件，没有警告。
- `make dm` 与 `make dm-x86` 的产物和两个镜像里钉住的二进制逐字节相同。

### GoF 对照

- `pci_vdev_ops` 是**策略**：每种设备一张函数表，沿用 ACRN 和本仓库 virtio 的做法。
- `vdev_cfgread` / `vdev_cfgwrite` 返回 0 表示“已处理”，否则走核心的默认处理：一个两环的**职责链**（设备先，核心后）。
- `bar_access` 是**适配器**（D2）。
- 放弃的方案：给每个寄存器建一个“寄存器对象”（ACRN 没有，几十个字节用一个 `switch` 更直白）。

## 验证

- host 测试 `pci_core_test` 93 项，也在 ASan / UBSan 下跑过：
  - **hostbridge**：vendor / device / class / header type，1 / 2 / 4 字节读；
  - **只读位**：ID、class、子系统、header type 写不进；cache line、中断线、0x40 起可写；
  - **命令寄存器**：只有 0x077F 可写；
  - **状态寄存器**：写 1 清除 bit 8、11–15，只读位不变，dword 写同时改命令和状态；
  - **没有设备、未对齐、奇数字节、越过 255**：读全 1，256–259 读 0；
  - **BAR**：
    - 分配按大小对齐、向上取 2 的幂、最小 16、写进寄存器、打开解码；
    - 32 位与 64 位的大小探测（解码打开时 BAR 不动）；
    - 移动时丢掉低位，旧地址不再解码；
    - 关闭解码后哪个 BAR 都不应答，期间的移动在重新打开时生效；
    - 64 位 BAR 先写低半再写高半移到 4 GB 以上、只改低半、先高后低移回，每一步旧地址都不再解码；
    - 同样大小的 BAR 移到另一个上不解码，移开后对方的区间仍在（`decoded` 防护）；
    - 读写按宽度截断，8 字节拆成两次 4 字节；
    - 区间表里已有的地址：分配返回 `-EEXIST`；4 GB 以上的窗口只给 64 位 BAR；
  - **设备回调优先**；
  - **错误参数**（含大于 2 GB）、窗口用尽 `-ENOSPC`、`vdev_init` 失败后插槽仍空、它已分配的 BAR 不再解码（否则区间表留着已释放的设备）、`init_pci` 清掉旧设备和它们的区间。
- 回归：host-test、`check-arch-boundary`、`test-x86-stub` 绿。DM 二进制没变（见 D4），所以不跑 QEMU gate。

## 不在本票

- CF8/CFC 与 PIO io_req（DM-012/AMD）；
- ECAM（DM-012/ARM，DM-Extended）；
- virtio-pci（DM-006/AMD）；
- MSI / MSI-X；
- 直通设备的配置空间。
- 验收里的“VM2 的 `lspci` 正确”随 AMD-DM 出口 gate（H-269 的检查项已有 `lspci`）。

## 已知限制

- BAR 窗口只分配不回收：`vdev_init` 失败的设备占过的地址不还。`init_pci` 重置整个窗口。
- 移到别的区间上的 BAR 不解码，只打印一行，不报告给 guest（真硬件上这是 guest 的错误配置）。

## 评审（独立子代理，gate ① 与 gate ② 合并，2026-12-02）

- gate ①：approve，只有文档修改。
- gate ②：changes requested，2 个主要、3 个次要、3 个 nit。

评审者跑了 32 个变异，用一个探针程序核对 64 位 BAR 两种顺序的移动，并按 Linux 的 `__pci_read_base` 核对大小探测（解码开、关两种情况）。修改后又跑了 12 个变异，全部被杀。

| # | 级别 | 内容 | 处置 |
|---|---|---|---|
| 1 | 次要 | “字段顺序都相同”说过头了 | 改为“源码级兼容子集”，列出差异和 DM-006/AMD 要补的东西 |
| 2 | 次要 | 缺 ADR 依据 | 引 ADR-0032 §6，说明与 ADR-0024 §2 / §3 的关系 |
| 3 | nit | 去掉 PCIe capability 的理由写错 | 改为“没有 capability 链，root-port capability 会让 Linux 把主桥当 root port” |
| 4 | 次要 | 归属 | NOTICE 加一条（bhyve / NetApp 的接口，实现自写） |
| 5 | nit | Mermaid 用了继承箭头 | 改成依赖 `..>` |
| 6 | nit | “窗口只分配不回收”只写在 spec 里 | 代码里加 `ponytail:` 注释 |
| 7 | nit | 最小 16 字节，不是 ACRN 的一页 | 写明理由和改的时机 |
| 8 | 主要 | `bar_access` 不拆 8 字节、不按宽度截断，vendor 进来的 ACRN virtio 会拒绝 8 字节访问 | 照 ACRN `pci_emul_mem_handler` 拆分、截断，测试改为两次 4 字节 |
| 9 | 主要 | 变异存活：`decoded` 防护、64 位高半拼接、DEVSEL 的 W1C 掩码、`vdev_init` 失败的清理、2 GB 上限 | 每项加断言；低半单改的变异是修改后才发现的，也补上 |
| 10 | 次要 | 分配时登记失败却返回 0 | 返回 `-EEXIST` |
| 11 | 次要 | 32 位 BAR 可能被放到 4 GB 以上 | 返回 `-ENOSPC` |
| 12 | 次要 | 2 GB 上限没写 | 写进头文件注释 |
| 13 | nit | offset 256 处 3 字节读返回 0 | 先校验宽度 |
| 14 | nit | 错误信息总说 overlaps | 打印错误码 |
| 15 | nit | `sizing` 只写不读 | 注释写明是信息性的，与 ACRN 一致 |

提交：沿用 `mem.c`、virtio 的先例，三个提交：
- 核心 + 主桥 `[device_virt]`；
- 测试 + Makefile 规则 `[tests]`；
- 文档 + NOTICE `[docs]`。

核心没有链进任何二进制，每个中间提交都能构建。
