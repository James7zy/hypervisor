# XL-004a：INTID 所有权表与查询 —— 切片报告

> 日期：2026-11-29。Linear [H-137](https://linear.app/jamestam/issue/H-137/xl-004-intid-所有权与路由协议)。
> 设计见 [spec](../superpowers/specs/2026-11-29-xl004-intid-owner-design.md)。

## 交付

- `hypervisor/common/irq/intid_owner.c`：1024 项所有权表（owner + vmid），
  arch-neutral、host 可测；越界查询返回 `~0ULL`，重复认领拒绝。
- 启动时由 board 文件填入本板的 EL2 认领：15（kick SGI）、25（maintenance）、
  26（CNTHP）、27（vtimer）、33（PL011）。
- hypercall `HC_INTID_QUERY`（module IRQ=4，Service-only）：x1 = owner 字
  （bits[1:0] owner、bits[15:8] vmid）；HSM `HV_HSM_IOCTL_INTID_QUERY`。
- 编码：`UNASSIGNED/EL2/SERVICE/USER_VM`（后两者本片无生产者，属协议预留）。

## 与分发清单的一致性

`irq_handler.c` 仍按 INTID 分发（15/25/26/27/33），与 board 文件的认领清单
一一对应；新增 EL2 INTID 时两处同步修改（host 侧无法断言 arch 常量，见 spec）。

## 验证

- `make host-test`：新增 `intid_owner` 14 断言（初值、重复认领、越界、编码位）。
- `make test`：26 ALL PASS + VSPI + IRQINJ（受控红 pause_fault 除外）；irqinj 的
  VM0 追加三条查询断言（33→EL2、40→未分配、1024→EINVAL）。
- Linux gate：回归 **3/3 PASS**。

## 已知缺口

- 认领/释放 API（PTDEV，HV-019）；本表当前只读。
- GICD IROUTER 的运行时校验未接入本表（本片只做所有权，不做路由执行）。
