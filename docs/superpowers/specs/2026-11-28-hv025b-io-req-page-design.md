# HV-025b：io_req 共享页映射与 GPA 暴露

> **Status:** 设计（关卡①）。日期 2026-11-28。范围锁：单切片、一个会话。
> Linear [H-147](https://linear.app/jamestam/issue/H-147/hv-025-io-req-共享页与-slot-状态机)。
> 前置：HV-025a（布局 + 状态机）已合入 `dev`。设备转发（HV-023b）与完成唤醒不在本片。

## 背景与事实

HV-025a 只交付了纯逻辑：`struct io_req_page`、slot 状态机和 host 测试。共享页还没有
内存、没有 guest 可见地址，Service VM 无从访问；H-147 因此保持 In Progress。

本片把这张页变成 Service VM 能读写的真实内存，并给 guest 一个查 GPA 的 hypercall。
唤醒路径等 HV-023b 有真实阻塞点后再做，避免在没有消费者的切片里先造调度等待态。

已确认的代码事实：

- `vm[0]` 是 Service VM（`vm_is_service` = `id == 0`，ADR-0014 静态拓扑）。
- Stage-2 设备区 `[0, 1 GB)` 按 2 MB 块 identity 映射，GIC 与 PL011 各留一个 2 MB
  洞；PL011 洞是 `[0x09000000, 0x09200000)`，洞内只有 4 KB 的 vuart 区
  `[0x09000000, 0x09001000)` 由 MMIO bus 处理。
- `s2_map()` 支持在未映射处建立 4 KB 页；不支持拆分已有块。
- EL2 Stage-1 用 L1[1] 对 `[0x40000000, 0x80000000)` 做 identity 映射，hypervisor BSS
  在其中；PA == VA 成立。
- hypercall 已经是表驱动、append-only；`HC_VERSION` 当前 0.2（ADR-0022/0028）。

## 目标

1. 每个 VM 一张 4 KB `struct io_req_page`，放在 hypervisor BSS，4 KB 对齐；`vm_init`
   时全部初始化成 `FREE`。
2. Service VM 的 Stage-2 在 PL011 洞内映射所有 VM 的页：
   `BOARD_IO_REQ_IPA + i * 4 KB`，Normal WB、RW、XN。
3. 新增 hypercall `HC_IO_REQ_PAGE`（module IO=2, index 0）：Service VM 按 vmid 查
   该 VM 页在 **Service VM 地址空间**里的 IPA；非 Service VM 一律 `HC_EPERM`
   （表里的 `HC_ROLE_SERVICE`）。
4. `HC_VERSION` 升到 0.3，反映新增调用。
5. host 测试覆盖页注册表；QEMU 新增 dual SVM 场景，验证 IPA 可用、页内容为 FREE、
   读写成功、非 Service VM 被拒。

## 非目标

- 不做 HV-023b 的 MMIO 未命中转发；不发布/消费真实请求。
- 不做 vCPU 阻塞与完成唤醒（等 HV-023b 的真实等待点）。
- 不做 Linux DM 的映射与 ioctl；本片只保证 Service VM 的 Stage-2 可访问。
- 不引入通用页分配器；页数固定，BSS 静态数组。
- 不改 HV-025a 的布局、状态机和 slot 所有权。

## 设计

### 页的存放与注册

`io_req.c` 增加一个固定上限的静态数组和一个注册表接口（纯逻辑，仍可 host 编译）：

```c
#define IO_REQ_MAX_PAGES 8U
#define IO_REQ_PAGE_SIZE 0x1000ULL

void io_req_pages_init(u32 count);              /* 置 count 张页为 FREE */
struct io_req_page *io_req_page_get(u32 idx);   /* idx >= count 返回 NULL */
```

数组 `__attribute__((aligned(4096)))`。Stage-2 映射前由 `s2_map` 自己检查 4 KB
对齐；不对齐会返回 `S2_EINVAL`，Service VM 起不来，失败可见。

`vm_init` 在 arch 初始化之前调用 `io_req_pages_init(NR_VMS)`，并用编译期断言
`NR_VMS <= IO_REQ_MAX_PAGES` 兜住配置。

### 地址与所有权

- `BOARD_IO_REQ_IPA = 0x09100000`：PL011 2 MB 洞里、vuart 4 KB 区之外，默认未映射。
- 只有 Service VM 的 Stage-2 映射这些页；用户 VM 看不到自己的页（与 ACRN 一致：
  页属于 Service VM 一侧）。
- `struct vm` 增加 `u64 io_req_base_ipa`，只在 Service VM 上非零，表示“所有页在我
  地址空间的基址”。hypercall 用 `caller->io_req_base_ipa + target->id * 4 KB` 计算，
  不跨 VM 写字段。

### 映射时机

`stage2_init()` 在 `stage2_build()` 自检与 `CONFIG_SVM_S2PERM` fixture 都通过之后、
`stage2_flush_vm()` 之前追加映射。fixture 会重跑 `check_table`/`check_leaves`，提前
映射会让 PL011 L2 下出现 L3 页并改变 `dev_bytes`，所以顺序不能变：

```mermaid
flowchart TD
    A["stage2_build(root)"] --> B["自检 dev_bytes / ram_bytes"]
    B --> C{"CONFIG_SVM_S2PERM ?"}
    C -->|是| D["svm_s2perm_fixture(root)"]
    C -->|否| E{"m->id == 0 ?"}
    D --> E
    E -->|是| F["for i < NR_VMS:<br/>page = io_req_page_get(i)<br/>page 为 NULL 则 EINVAL<br/>s2_map(BASE + i*4K, page)"]
    F --> G["m->io_req_base_ipa = BOARD_IO_REQ_IPA"]
    E -->|否| H["不映射"]
    G --> I["stage2_flush_vm()"]
    H --> I
```

### hypercall

```c
#define HC_MOD_IO       2
#define HC_IO_REQ_PAGE  HC_ID(HC_MOD_IO, 0)
```

- 调用者：仅 Service VM（表项 `HC_ROLE_SERVICE`）。
- `a1`：目标 vmid（`vm[].id`，0..NR_VMS-1）。
- 返回：`x1 = Service VM 地址空间里的 IPA`；`HC_OK`。
- 失败：高位非零 / 没有该 vmid / 该页未注册 / Service VM 自己没有映射基址 →
  `HC_ENODEV`；非 Service VM → `HC_EPERM`。

```mermaid
sequenceDiagram
    participant S as Service VM
    participant H as hypercall_dispatch
    participant V as vm[target]
    S->>H: HVC HC_IO_REQ_PAGE(vmid)
    H->>H: 角色检查 + vm_by_id + io_req_page_get
    H-->>S: x1 = io_req_base_ipa + id*4K
    S->>S: 读写该 IPA（Stage-2 已映射 Normal RW）
```

### 设计模式检查

复用已有的 hypercall 表驱动分发（表项 = 策略，handler = 操作），不为一个调用引入
新框架；页注册表是固定数组 + 索引，不需要分配器或工厂。没有可复用的模式被重复实现，
也没有引入不必要的间接层。

## 不变量

1. 页的 PA 4 KB 对齐；只有 Service VM 把它们映射进 guest。
2. slot 索引 = vCPU 索引；页的发布/完成顺序仍由 HV-025a 的 acquire/release 规则保证。
3. 用户 VM 无法通过自己的 Stage-2 访问任何 io_req 页。
4. 页初始化在 guest 第一次运行之前完成，guest 读到的 slot 状态是 `FREE`。
5. hypercall 的 IPA 是 Service VM 视角；其他 VM 不会得到有意义的地址。

## 验证

- **Host RED→GREEN**：`tests/host/io_req_test.c` 增加 `io_req_pages_init` /
  `io_req_page_get` 用例：两张页都初始化为 FREE、指针不同、越界/未初始化返回 NULL。
  RED 阶段新 API 未实现，编译失败；GREEN 后通过。
- **QEMU**：新增 `tests/svm/cases/ioreq.c` + `tests/svm/expect/ioreq.txt`，dual SVM
  同一二进制：
  - Service VM 查到 vmid 0/1 的 IPA，二者相差 4 KB；
  - 读 IPA 处页的 16 个 slot，全部 `processed == FREE`；
  - 写 `reqs.mmio.address` 再读回，证明 RW 映射；
  - 用户 VM 调 `HC_IO_REQ_PAGE` 得到 `HC_EPERM`，且不访问页。
- **回归**：`HC_VERSION` 0.3 同步更新 `tests/host/hypercall_test.c`、`hcall.c` 与
  `expect/hcall.txt`；`make host-test`、`make test`、`make test-linux`、
  `check-arch-boundary`、x86 stub 构建保持 green。
- 独立测试专家在待验 commit 上复跑并给出门禁原文。

## 风险与已知缺口

- BSS 的 4 KB 对齐依赖链接器；映射失败会让 Service VM 起不来，不会静默错位。
- IPA 落在 PL011 洞内，是保留窗口：洞内其余地址访问仍会 fault 并 park。文档写清。
- Linux Service VM 的 DM 将来必须用 **Normal** 映射访问该 IPA（`memremap` WB），
  不能用默认 Device `ioremap`，否则 Stage-1/Stage-2 属性冲突。本片不实现 DM。
- 没有唤醒：`completion_polling` 仍只是字段；HV-023b 接入后才有等待语义。
- 每例只跑一次；并发正确性仍靠审查与后续 HSM/DM 场景。
