# HV-039：MEM_REGION 逐页翻译

> 2026-12-01。设计见 [spec](../superpowers/specs/2026-12-01-hv039-mem-region-per-page-design.md)，
> 结果见[切片报告](../reports/2026-12-01-hv039-mem-region-per-page.md)。前作：
> [HSM-004a](2026-11-29-hsm004-memory-region.md)。

## 做了什么

- `hc_vm_mem_region()` 的 MAP 改为逐页：每个 4 KB 源页都用调用者 Stage-2 单独翻译，
  再以单页调用 `vm_arch_mem_region()`；任一页失败就 UNMAP 已映射的前缀并返回错误。
- `len = 0`、`len`/`ipa`/源 GPA 不是 4 KB 倍数、源 GPA 回绕、源区间碰到 io_req 窗口
  （页属于 EL2，不是 Service VM 的），都在通用层返回 `HC_EINVAL`。
- `hypercall.h` 新增 `HC_MEM_PAGE`，注释更正为 `a4` 是调用者 GPA。UNMAP/PROTECT 不变。

## 为什么这样做

- 原实现只翻译首页，按 `len` 映射连续 PA；区间跨过 Service VM 的 RAM 末尾时，
  后续物理页没有经过任何归属检查。
- 循环放在 common：arch 只提供单页钩子，AMD/Intel 后端不用各写一遍同一校验。
- 对齐校验必须上移：arch 只看到 4 KB，原先由 arch 对整个 `len` 做的检查失效。

## 用法

HSM 侧不变：`HV_HSM_IOCTL_MEM_REGION` 仍只发单页。多页 MAP 时，源区间在调用者
地址空间里必须逐页都有映射，PA 可以不连续。
