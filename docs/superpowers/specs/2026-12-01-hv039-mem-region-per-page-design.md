# HV-039：MEM_REGION 逐页翻译与归属校验

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-200](https://linear.app/jamestam/issue/H-200)。批次 HV-Isolation-MultiArch（时间盒至 2026-12-21）。
> 前置：HSM-004a（[设计](2026-11-29-hsm004-memory-region-design.md)）。

## 问题

`hc_vm_mem_region()` 的 MAP 只用调用者（Service VM）的 Stage-2 翻译 `a4` 的**首页**，
再把 `pa..pa+len` 当作连续物理区间交给 `vm_arch_mem_region()`。`len > 4 KB` 时，
第二页起的 PA 没有经过调用者 Stage-2 校验：Service VM 只要让区间跨过自己 RAM 的末尾，
就能把不属于自己的物理页（另一 VM 的 RAM、EL2 镜像）映射进目标 VM。这是隔离缺陷。

## 设计

逐页翻译放在通用层 `common/hypercall/hypercall.c`，arch 只提供已有的单页
`vm_arch_gpa2hpa()` 与 `vm_arch_mem_region()`，AMD/Intel 后端直接复用，不新增钩子。

```mermaid
sequenceDiagram
    participant S as Service VM
    participant H as hc_vm_mem_region（common）
    participant A as vm_arch_*（arch）
    S->>H: MAP(target, ipa, gpa, len)
    H->>H: 校验 len≠0、ipa/gpa/len 4 KB 对齐、gpa+len 不回绕、不碰 io_req 窗口
    loop 每页 off = 0, 4K, …
        H->>A: vm_arch_gpa2hpa(caller, gpa+off)
        alt 未映射（不属于调用者）
            H->>A: vm_arch_mem_region(target, UNMAP, ipa, off)
            H-->>S: HC_EINVAL
        end
        H->>A: vm_arch_mem_region(target, MAP, ipa+off, pa_i, 4K)
        alt 失败
            H->>A: 回滚已映射前缀 UNMAP(ipa, off)
            H-->>S: HC_EBUSY / HC_EINVAL（沿用原映射）
        end
    end
    H-->>S: HC_OK
```

- **归属**：一页在调用者 Stage-2 中有映射，即视为调用者拥有，与 ACRN
  `set_vm_memory_regions` 对每个 region 校验 HPA 属于 Service VM 的意图一致。
  例外是 io_req 窗口（`caller->io_req_base_ipa` 起 `IO_REQ_MAX_PAGES` 页）：它映射在
  Service VM 里，但页属于 EL2。转映射给 VM j 后，VM j 能读取并伪造 VM i 的请求和完成值，
  所以源区间与窗口有交集就返回 `HC_EINVAL`（关卡②评审发现，旧实现同样有此洞）。
- **原子性**：任一页失败，撤销本次已映射的前缀 `[ipa, ipa+off)`，返回错误；回滚
  本身失败时打印并照常返回原错误（与 arch 的 `stage2_rollback` 同一处理）。
- **对齐**：`len`、`ipa`、`gpa` 不是 4 KB 倍数时在通用层直接拒绝。原实现依赖 arch
  对 `len` 的整体校验；逐页调用后 arch 只看到 4 KB，必须由通用层补上，否则
  `len = 0x1800` 会多映射半页。
- ABI 常量 `HC_MEM_PAGE`（4 KB）加入 `hypercall.h`，并更正注释：`a4` 是调用者
  GPA，不是 PA。ABI 编码不变。
- 选用模式：无新模式，沿用已有的 arch 钩子表（Bridge 形态）；放弃把逐页循环下沉到
  arch（会让三家各写一遍同一校验）。

## 不做

- 块粒度映射优化（票面不做项）。
- 区分调用者 Stage-2 中的 RAM 与设备窗口：`vm_arch_gpa2hpa` 不返回属性，Service VM
  仍可把自己被授权的设备页以 Normal WB 映射给别的 VM。归 XL-003/ARM（H-220，设备窗口
  按 VM 授权）处理，记为已知缺口。**2026-12-01 已由 XL-003/ARM 关闭**：MAP 的源区间限定在
  调用者配置的 RAM 内（同时取代下面的 io_req 特判）。
- 每页一次加锁与一次 VMID 广播 TLBI 的性能：`s2_map_leaf` 每建一页都置 flush，N 页即
  N 次；当前 HSM 只发单页。触发条件：出现多页 MAP 的消费者（DM-004 guest RAM）。
- 并发：逐页调用后 `s2_op_lock` 不再覆盖整个区间。两个 Service VM vCPU 同时改同一个
  paused 目标时可能交错，回滚碰到对方的洞会提前停止。今天 HSM 串行发单页，不会发生；
  触发条件同上，届时在通用层按目标 VM 加锁。
- 调用者自身为只读的页：MAP 一律以 RW 映射给目标。只有 `CONFIG_SVM_S2PERM` 测试
  fixture 给 Service VM 只读页，生产配置没有；随 XL-003/ARM 的授权模型一起处理。

## 验收

- host-test（`tests/host/hypercall_test.c`）新增：
  1. 区间跨过调用者 RAM 末尾 → `HC_EINVAL`，越界页未被映射，已映射前缀被 UNMAP 回滚；
  2. 调用者 GPA 对应的 PA 不连续 → 每页按各自 PA 映射；
  3. `len = 0` 与 `len` 非 4 KB 倍数 → `HC_EINVAL`，arch 未被调用。
  4. arch 在第二页失败 → 原错误码，第一页被回滚；源区间落入或伸进 io_req 窗口 →
     `HC_EINVAL`，arch 未被调用。
- `make host-test`、`make test`、`make test-linux` 全绿。
- **可能的假阳性**：mock 的 `vm_arch_gpa2hpa` 对任意 GPA 都成功时，用例 1 分不出新旧
  实现；只检查返回码、不检查越界页有没有被 MAP，又会漏掉回滚缺失。所以 mock 模拟调用者
  RAM 末尾，用例 1 同时断言 arch 调用记录。
