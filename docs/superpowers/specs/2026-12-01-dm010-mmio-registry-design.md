# DM-010：MMIO 设备注册表与请求分发

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-162](https://linear.app/jamestam/issue/H-162)，批次 DM-Core（静态部分，时间盒至 2027-01-03）。
> 依赖 DM-001（H-112，已合入）。策略：[ADR-0024](../../adr/0024-device-model-reuse-acrn-contract.md)——接口取 ACRN 的子集。

## 问题

DM-001 的 `dm_emulate_mmio()` 对所有访问都按“没有设备”处理。virtio-mmio（DM-006/ARM）与之后的设备要按
地址区间挂到 DM 上；ADR-0024 计划以后 vendor ACRN 的 virtio 代码，它们调的是 ACRN 的 `register_mem()`。

## 设计（本片）

- **接口照 ACRN `mem.h`**（`devicemodel/include/mem.h`、`devicemodel/core/mem.c`），签名不改，便于以后
  vendor 的代码直接调用：
  - `typedef int (*mem_func_t)(struct vmctx *ctx, int vcpu, int dir, uint64_t addr, int size,
    uint64_t *val, void *arg1, long arg2);`
  - `struct mem_range { name, flags, handler, arg1, arg2, base, size }`，字段顺序与 ACRN 相同；`flags`
    （`MEM_F_READ/WRITE/RW`）接受但不执行——ACRN 的每个注册者都会写它（评审 M1），去掉它 vendor 的
    代码就编不过。
  - `register_mem()`：区间为空、溢出或与已有区间重叠返回 `-EINVAL` / `-EEXIST`，表满 `-ENOSPC`。
  - `unregister_mem()`：按 `base` + `size` 精确匹配删除，否则 `-ENOENT`。
  - `emulate_mem(ctx, req)`：整个访问 `[addr, addr+size)` 落在某个区间内才分发（ACRN 只看起始地址，
    跨界访问会让设备读到自己区间外的偏移——这里拒绝），否则 `-ESRCH`；调用设备回调，`vcpu` = 槽号
    （槽号即 vCPU 号，ADR-0035）。
- **数据结构**：固定 32 项的表，线性查找。`ponytail:` 注释写明上限与触发条件（设备数超过 32，或查找
  出现在延迟剖面里时换有序表 / 区间树，即 ACRN 的 RB 树）。DM 单线程，表不加锁；加 I/O 线程时补读写锁。
- **`dm_emulate_mmio()`** 改为先 `emulate_mem()`：成功即返回 0；`-ESRCH` 或设备回调失败按 DM-001 的
  “空总线”处理（读全 1、写丢弃）并计为未命中。
- **未命中日志限速**（DM-001 移交项）：只打印前 16 次未命中，第 16 次后打一行“further misses not
  logged”，计数照常。
- **测试设备**：`devicemodel/hw/testdev.c`，`--test-dev` 才注册，覆盖 HSM 测试契约里的 4 字节测试地址
  （`HV_HSM_IO_TEST_IPA`，ADR-0035 列为测试专用）：读返回 `HV_HSM_IO_READ_MAGIC`，写接受并丢弃。它让 Linux
  gate 证明“io_req 分发到已注册的设备”，并让 VM1 的探测拿到正确的值。
- **HSM 的 DM 崩溃恢复**（H-221 的 ponytail，触发条件随 DM-001 成立）：不在本片，已建
  [H-245](https://linear.app/jamestam/issue/H-245)；`hsm.c` 的注释改指向它。
- 选用模式：沿用 ACRN 的“区间 → 回调表”（表驱动的 Strategy/Command 组合，回调 + `arg1/arg2` 上下文），
  不另造设备对象或总线抽象。

```mermaid
flowchart LR
    W["vm_wait_ioreq"] --> E["dm_emulate_mmio"]
    E --> M["emulate_mem：查表"]
    M -- 命中且整段在区间内 --> H["设备回调 handler(ctx, vcpu, dir, addr, size, &val, arg1, arg2)"]
    M -- -ESRCH / 回调失败 --> U["空总线：读全 1，写丢弃；前 16 次打日志"]
    H --> C["vm_notify_request_done"]
    U --> C
```

```mermaid
classDiagram
    class mem_range {
        +const char *name
        +mem_func_t handler
        +void *arg1
        +long arg2
        +uint64_t base
        +uint64_t size
    }
    class mem {
        +register_mem(range)
        +unregister_mem(range)
        +emulate_mem(ctx, req)
    }
    class testdev {
        +testdev_init()
    }
    mem "1" o-- "0..32" mem_range
    testdev ..> mem : register_mem
```

## 不做

- PIO 总线（x86，随 AMD-DM）；ACRN 的 fallback 表与 `MEM_F_IMMUTABLE`。
- 区间树 / hint 缓存（见上 ponytail）。
- 设备回调里的跨 vCPU 并发（单线程）。
- 未命中日志限速的单独测试：一个计数分支，评审目视确认（16 行、后缀只在第 16 行出现、按进程计数，
  不影响 DM-001 步骤的两行），不为它在 host 测试里截获 stdout。

## 验收

- host `mem_test`：注册、重叠 / 空 / 溢出拒绝、表满、注销、整段在区间内才命中、跨界与未命中返回
  `-ESRCH`、回调拿到正确的 `vcpu`/`addr`/`size`/`arg`；`dm_test` 加一条：注册的设备优先于空总线。
- Linux gate：`hyper-dm --vmid 1 --test-dev`，VM1 探测返回 0（读到魔数），DM 报 `io_req 2 unhandled 0 hsm 2`；
  DM-001 的未命中步骤保持不变。
- `make host-test`、`make test`、`make test-linux`（3 次）全绿。
