# XL-012：每 VM 一条 MMIO 总线 —— 设计

> 2026-12-02。Linear [H-210](https://linear.app/jamestam/issue/H-210)。决定见 [ADR-0006 2026-12-02 修订](../../adr/0006-mmio-trap-and-emulate-bus.md)。

## 目标

不同 VM 能有不同的仿真设备集合（DM-Core 动态 VM 的前提）；同一地址在两个 VM 上可以是不同设备。

## 范围（锁定）

- 做：`struct mmio_bus` 嵌进 `struct vm`；`mmio_bus_*` 带 VM 参数；数据中止（含 ISV=0 指令解码路径）按出错 VM 查找；
  vGICv3、vuart 在每个 VM 的总线上注册；io_req `type` 预留 PORTIO / PCICFG 编号。
- 不做：PIO 总线（x86，AMD-Core）、PCI 配置空间、运行期增删设备（DM-004）、vuart 基址与 Stage-2 窗口的一致性检查
  （ponytail 记在代码与 ADR-0014）。

## 设计模式

- **复用**：ACRN 的 `register_mmio_emulation_handler(vm, …)` 形状；总线仍是 ADR-0006 的表驱动 Chain-of-Responsibility
  式分发（按区间查 handler），只是从全局一份变为每 VM 一份。
- **放弃**：抽象成“总线对象 + 虚函数表”以便 PIO / PCI 复用——PIO 还没有实现，现在加只是间接层；等 AMD-Core 真的需要
  第二种总线时再提取。

```mermaid
sequenceDiagram
    participant G as VM1 的 vCPU
    participant A as arm64 数据中止
    participant B as vm[1].mmio
    participant D as 设备 handler
    G->>A: Stage-2 翻译 fault（IPA）
    A->>B: mmio_bus_has(v->owner, ipa)
    alt 有区域
        A->>B: mmio_bus_dispatch(v->owner, acc)
        B->>D: handler(acc, ctx)
    else 没有区域
        A->>A: 转发给 Service VM（io_req）
    end
```

## 验收

- host：`mmio_test` 两个 VM 注册同一地址互不干扰、各自 8 槽；`data_abort_test` 从 VM1 访问只在 VM0 上的设备时调不到它
  （ISV 与 ISV=0 两条路径；把三处 `v->owner` 换成 `&vm[0]` 的变体会失败）；`io_req_test` 钉住预留编号。
- `make test`、`make test-linux` ×3、`make test-x86-stub`。
