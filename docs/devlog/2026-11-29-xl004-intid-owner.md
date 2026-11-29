# XL-004a：INTID 所有权表

> 2026-11-29。设计与结果：[spec](../superpowers/specs/2026-11-29-xl004-intid-owner-design.md)
> / [报告](../reports/2026-11-29-xl004-intid-owner.md)。

## 做了什么

- common 层的 1024 项所有权表 + `HC_INTID_QUERY` + HSM ioctl。
- board 文件填入 EL2 认领（15/25/26/27/33），vm_init 调用。

## 踩到的边界检查

`INTID_OWNER_EL2` 命中 arch-boundary 的 `_EL2` 规则（`[A-Za-z0-9]_(EL[0-3])`），
改名 `INTID_OWNER_HYP` 后通过；x86 stub 板补了空的 `board_intid_owners_init`。

## 结果

host 14 断言、irqinj 追加查询断言、`make test` 全绿；Linux gate 见报告。
