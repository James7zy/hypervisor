# XL-004a：INTID 所有权表与查询接口

> **Status:** 设计（关卡①）。日期：2026-11-29。归属
> [H-137](https://linear.app/jamestam/issue/H-137/xl-004-intid-所有权与路由协议)。
> 前置：HV-015/016/017/018（GIC 初始化、vGIC 模拟、注入、maintenance）、
> HSM-005 注入接口。

## 问题

物理 INTID 目前由代码隐式认领：`irq_handler.c` 按编号分发（kick SGI、PPI 27、
PL011 33、maintenance 25、CNTHP），没有一张显式的所有权表。后果：

- PTDEV（HV-019）或 DM 无法在认领前查询「这条物理 INTID 是否已被 EL2 占用」，
  重复认领会把控制台或 vtimer 的中断交给别的 VM；
- 没有单一事实来源，新增设备中断时只能靠约定。

## 目标

一张静态、启动时填入的 **物理 INTID 所有权表**，作为 HV/HSM/DM 唯一的路由
依据，并提供只读查询：

| INTID | 归属 | 用途 |
|---|---|---|
| 15 | EL2 | kick SGI |
| 25 | EL2 | vGIC maintenance PPI |
| 26 | EL2 | EL2 背景/时间片定时器（CNTHP） |
| 27 | EL2 | vtimer PPI（HW=1 转发） |
| 33 | EL2 | PL011 console SPI |
| 其它 | 未分配 | 可由 HV-019 的 PTDEV 认领（本片不实现认领） |

- 归属编码：`UNASSIGNED=0`、`EL2=1`、`SERVICE=2`、`USER_VM=3`（后两者由 PTDEV
  填写，本片只定义编码）。
- 表内容来自 board 配置（`vm_configs.c` 的静态表），逻辑在 common，arch 只提供
  board 常量。

## ABI

```c
#define HC_MOD_IRQ        4
#define HC_VM_INJECT_IRQ  HC_ID(HC_MOD_IRQ, 0)
#define HC_INTID_QUERY    HC_ID(HC_MOD_IRQ, 1)   /* a1=intid -> x1=owner word */

/* x1: bits[1:0] owner, bits[15:8] vmid（owner=USER_VM 时有效） */
#define HC_INTID_OWNER_UNASSIGNED 0ULL
#define HC_INTID_OWNER_EL2        1ULL
#define HC_INTID_OWNER_SERVICE    2ULL
#define HC_INTID_OWNER_USER_VM    3ULL
```

- 仅 Service VM 可查询；`intid >= 1024` → `HC_EINVAL`。
- 未分配的 INTID 返回 `UNASSIGNED`，不是错误。
- HSM ioctl：`HV_HSM_IOCTL_INTID_QUERY`（`_IOWR`，struct {intid, owner}）。

## 设计

- `hypervisor/common/irq/intid_owner.c`（新）：表与查询，arch-neutral；
  `struct intid_owner { u8 owner; u8 vmid; }`，初值由 board 配置填入。
- `arch/arm64/board/qemu_virt/board.c`（board 层）提供 `board_intid_owners_init()`：
  认领 15/25/26/27/33 → EL2，`vm_init` 启动时调用（放在 board 层而不是
  `vm_configs.c`，避免把 intid_owner 链接进只为配置数据而链接 vm_configs 的
  host 测试）。
- `irq_handler.c` 不改变分发逻辑（表是权威记录，不是新的分发路径）；后续 PTDEV
  认领时必须先查表，冲突返回 `HC_EBUSY`。
- 单一事实来源：EL2 认领的 INTID 列表只在 board 文件里出现一次。与
  `irq_handler` 分发常量的「集合相等」无法在 host 侧断言（arch 文件不参与 host
  链接），改为在实现记录里列明两处清单、新增 EL2 INTID 时同步修改。

## 非目标

- 认领/释放 API（属 HV-019 PTDEV）。
- 运行时改路由、GICD IROUTER 校验（本片只读）。
- DM 侧的使用（DM-005 之后）。

## 测试

- host：`intid_owner_test.c` — 初始表内容（15/25/26/27/33 = EL2，其余
  UNASSIGNED）、越界拒绝、owner/vmid 编码。
- `make test`：扩展 `irqinj`（VM0）：查询 33 → EL2；查询 40 → UNASSIGNED；
  查询 1024 → `HC_EINVAL`（打印三行 marker）。
- Linux gate：不新增用例（ABI 不影响既有路径），回归 3 次。

## 风险

- 表与 `irq_handler` 的常量可能漂移；host 测试做集合相等断言，新增 EL2 INTID
  时两边一起改（否则测试红）。
- SERVICE/USER_VM 两个编码在本片没有生产者；PTDEV 落地前它们是死值（有意，
  作为协议的一部分先固定下来）。
