# HV-043：common 不再出现 GIC 与 syndrome 词汇

> 2026-12-01。结果见[切片报告](../reports/2026-12-01-hv043-common-arm-semantics.md)；规则依据
> [ADR-0032](../adr/0032-multi-arch-targets-and-selection.md)。

## 做了什么

- 退出原因的计数在 common，EC→原因的映射在 `arch/arm64/vmexit/exit_reason.c`。新架构只需在自己的
  退出路径里把本架构的退出码映射到 `enum vcpu_exit_reason`。
- `make check-arch-boundary` 多了 `gic-terms` 规则：arch 以外的代码出现 `ESR`、`INTID`、`SPI`
  （含小写、带下划线前缀的标识符）就失败。

## 用法

被规则拦下时，正确做法是把代码移进 `arch/` 并通过 `*_arch_*` 钩子访问。确实需要暂留的，
在脚本 `exempt()` 里加一条，并在行尾写明负责删除它的票；没有票不加。
