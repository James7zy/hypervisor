# 仓库许可证：BSD-3-Clause，HSM 内核模块 GPL-2.0-only

> **Status:** Accepted。**日期:** 2026-12-01。**决策人:** 用户（许可证不由 agent 代定）。
> **修订:** ADR-0024 的「LICENSE 必须先定」一条由本 ADR 了结。
>
> **2026-12-23 修订**：[ADR-0047](0047-dm-virtio-source-layout.md) 取代第 5 条及下图中的 DM 源码存放位置。各文件许可、版权和根 `NOTICE` 登记要求不变。

## 背景

仓库的 `LICENSE` 一直是 `TBD`，源码 SPDX 头也写 `TBD`。这卡住了两件事：

- ADR-0024 规定 vendor ACRN DM（BSD-3-Clause）之前必须先定许可，DM-Core 整条线因此不能开工。
- Intel 后端计划主要移植 ACRN 的 `arch/x86`，同样是 BSD-3-Clause 代码。

同时仓库里已有一个 Linux 树外内核模块 `guest/hsm/`（ADR-0030），它只能用 GPL-2.0。
它的 UAPI 头 `hsm_uapi.h` 将来还要被用户态 DM include。

## 决策

1. **仓库整体用 BSD-3-Clause**，根目录 `LICENSE`。与 ACRN 同源，vendor ACRN DM、
   移植 ACRN `arch/x86` 都不产生许可冲突，也不需要在一个文件里混两种许可。
2. **`guest/hsm/` 用 GPL-2.0-only**。它链接 Linux 内核，只能是 GPL-2.0。
   `MODULE_LICENSE("GPL")` 保持不变（内核模块加载器对 "GPL" 与 "GPL v2" 同等对待）。
3. **`guest/hsm/hsm_uapi.h` 双许可 `GPL-2.0-only OR BSD-3-Clause`**。内核模块按 GPL 用它，
   BSD-3-Clause 的 DM 按 BSD 用它，ioctl 契约只维护一份。
4. **每个源文件第一行（脚本在 shebang 之后）写 SPDX 头**，以 SPDX 头为准；
   新文件不带 SPDX 头视为缺陷。
5. **根目录 `NOTICE`** 写明 ACRN 来源。vendor 的 ACRN 文件放 `third_party/acrn/`，
   保留原版权头，并在 `NOTICE` 里登记上游 commit。

```mermaid
flowchart LR
    subgraph repo["本仓库"]
        HV["hypervisor/、tests/、scripts/、guest/（除 hsm）<br/>BSD-3-Clause"]
        HSM["guest/hsm/ 内核模块<br/>GPL-2.0-only"]
        UAPI["guest/hsm/hsm_uapi.h<br/>GPL-2.0-only OR BSD-3-Clause"]
        DM["devicemodel/（将来）<br/>BSD-3-Clause"]
        TP["third_party/acrn/（将来）<br/>BSD-3-Clause，保留 Intel 版权头"]
    end
    ACRN["Project ACRN<br/>BSD-3-Clause"] -- "vendor，登记进 NOTICE" --> TP
    ACRN -- "移植 arch/x86（Intel 后端）" --> HV
    UAPI --> HSM
    UAPI --> DM
    TP --> DM
    Linux["Linux 内核<br/>GPL-2.0"] -- "链接" --> HSM
```

## Considered Options

- **BSD-3-Clause（选中）**：与 ACRN 同许可，vendor 和移植都只需保留版权头；研究项目对再利用最友好。
- **Apache-2.0**：否决。能接收 BSD 代码，但 vendor 进来的文件仍是 BSD-3-Clause，仓库会长期
  并存两种许可；它的专利条款对一个人维护的研究项目收益不大。
- **整个仓库 GPL-2.0**：否决。HSM 之外没有链接 GPL 代码的理由，反而让 ACRN 风格的 BSD 代码
  无法原样回流，也限制别人复用。
- **MIT**：否决。与 BSD-3-Clause 几乎等价，但和 ACRN 不同名，多一种许可文本没有收益。
- **`hsm_uapi.h` 用 `GPL-2.0 WITH Linux-syscall-note`（内核 uapi 惯例）**：否决。syscall
  note 是否覆盖树外模块的 ioctl 头有争议；双许可更直接。

## Consequences

- H-180 关闭后，DM-Core 不再被许可证挡住；ADR-0024 的 vendor 清单可以开始执行。
- 所有 SPDX `TBD` 改为 `BSD-3-Clause`，HSM 目录改为 `GPL-2.0-only`（一个 treewide 提交）。
- 以后新增文件必须带 SPDX 头；目前没有脚本检查，评审时看。若漏头反复出现，再把检查加进
  `make test` 的静态检查。
- Intel 后端移植 ACRN 代码时，被移植的文件保留 Intel 版权行，并在 `NOTICE` 登记来源 commit。
