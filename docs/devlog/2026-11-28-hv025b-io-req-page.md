# HV-025b：io_req 共享页的映射与 GPA hypercall

> 2026-11-28。实现 commit `96ce725`，测试 `1b70886`。报告见
> [切片报告](../reports/2026-11-28-hv025b-io-req-page.md)，设计见
> [spec](../superpowers/specs/2026-11-28-hv025b-io-req-page-design.md)。

## 它做什么

HV-025a 定义了 ACRN 兼容的 `struct io_req_page`（4 KB、16 个 256 B slot），但页没有
内存、没有 guest 可见地址。HV-025b 补上这两件事：

- 每个 VM 一张页，放在 hypervisor BSS，`vm_init` 在任何 guest 运行前把前 `NR_VMS`
  张页的 16 个 slot 全部置 `FREE`。
- Service VM（`vm[0]`）的 Stage-2 把这些页映射到自己的地址空间；
  `HC_IO_REQ_PAGE(vmid)` 返回该 VM 页在 Service VM 里的 IPA。
- 用户 VM 不映射、也查不到；表项 `HC_ROLE_SERVICE` 直接拒绝。

页里的请求/完成协议仍是 HV-025a 的所有权规则：

| 角色 | 动作 |
|---|---|
| faulting vCPU | 填 `type/completion_polling/reqs`，release-store `PENDING` |
| Service VM handler | acquire 到 `PENDING`，处理，写 `value`/`kernel_handled`，release-store `COMPLETE` |
| faulting vCPU | acquire 到 `COMPLETE`，读结果，`io_req_release` 回 `FREE` |

## 地址与映射

| 项 | 值 |
|---|---|
| 基址 `BOARD_IO_REQ_IPA` | `0x09100000`（PL011 2 MB 洞内，vuart 4 KB 区之外） |
| 每 VM 间距 | 4 KB（`IO_REQ_PAGE_SIZE`） |
| 属性 | Normal WB、RW、XN |
| 谁映射 | 只有 Service VM 的 Stage-2 |

映射在 `stage2_init()` 里、`CONFIG_SVM_S2PERM` fixture **之后**、`stage2_flush_vm()`
之前完成。顺序不能提前：fixture 会重跑 `check_table`/`check_leaves`，提前映射会让
PL011 的 L2 条目下出现 L3 页并改变 `dev_bytes`，fixture 会拒绝 VM0。

## Hypercall

| 字段 | 值 |
|---|---|
| id | `HC_ID(HC_MOD_IO, 0)` = `0x87000200` |
| 角色 | Service VM |
| `a1` | 目标 vmid（`vm[].id`，0 起） |
| `x1` | 目标页在 Service VM 地址空间的 IPA |
| 错误 | 非法/未注册目标 `HC_ENODEV`（-4）；非 Service VM `HC_EPERM`（-2） |

`HC_VERSION` 从 0.2 升到 0.3；`hcall` host 与 SVM 期望同步更新。

## 怎么用（Service VM 侧）

1. `hvc HC_IO_REQ_PAGE, x1=vmid`，从返回的 x1 得到 IPA。
2. 以 **Normal** 属性映射该 IPA（Linux DM 将来用 `memremap` 的 WB 模式；不要用默认
   Device `ioremap`，否则 Stage-1/Stage-2 属性冲突）。
3. 按 slot 索引（= vCPU 索引）读 `processed`、`reqs.mmio`；处理完写 `value`，再
   release-store `COMPLETE`。

## 验证

- host：`io_req PASS (158 assertions)`（含页注册表）、`hypercall PASS (68 assertions)`
  （查自己/对端、非 Service VM、越界 vmid、未注册页）。
- QEMU dual SVM `ioreq`：Service VM 查到两页、步长 4 KB、16 个 slot 全 `FREE`、
  写/读成功、非法 vmid `-4`；用户 VM 两次 `-2`。
- `make test` 26 组 ALL PASS；`make test-linux` `Linux XVM PASS`。

## 已知限制

- 没有 vCPU 阻塞与完成唤醒：`completion_polling` 仍只是字段，等 HV-023b 的真实等待点。
- 没有 MMIO 未命中转发：未注册设备仍 fail-closed。
- IPA 在 PL011 洞里是保留窗口；洞内其他地址仍 fault 并 park。
