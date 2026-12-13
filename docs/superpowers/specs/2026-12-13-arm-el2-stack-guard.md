# ARM：EL2 栈保护页

日期：2026-12-13 · 架构：ARM64 · 范围：`hypervisor/arch/arm64/`（boot、mmu、链接脚本）

- 来源：[xvisor/bao 差距分析](../../reference/arm/gap-analysis-vs-xvisor-bao.md) §3 未排期项“hypervisor 栈保护页”（开 Stage-1 之后才有基础；HV-038 已开）
- 风险：R2（EL2 启动路径与异常向量；不改 guest 可见行为）
- 时间盒：1 天
- 状态：已完成

## 背景与决定

EL2 各 pCPU 的栈紧挨着放：secondary 的栈是 `.bss` 里连续的一块，pCPU0 的启动栈在 `.bss` 末尾之上。哪个栈溢出，都会无声地写坏下面一个 pCPU 的栈（pCPU0 写坏的是编号最大的 secondary 栈），出错的地方离原因很远。

只加保护页还不够：EL2 自己的 fault 进 `panic_vector`，它在同一个栈上调 `printk`，第一次压栈就再次 fault，无限递归，串口上什么也没有。

决定（2026-12-13）：每个栈下方放一页不映射的保护页，`panic_vector` 先把 `sp` 重置到本 pCPU 栈顶。

镜像必须在 `0x40200000` 之前结束（链接断言；`el2_mmu_init` 只用一张 L3 表映射镜像），余量很小：develop 上 QEMU `linux_smmu` 只剩 0x570 字节，RK3588 `linux` 剩约 17 KB。第一版（每槽 4 KB 保护页 + 16 KB 栈，外加每 pCPU 4 KB 的 panic 栈）让 QEMU `test-linux` 链接失败（"HV overlaps SVM RAM backing"），RK3588 `linux` 同样失败（关卡② B1）。所以栈从 16 KB 缩到 12 KB，保护页放在原来 16 KB 的槽内，panic 栈也不另外分配。缩栈的依据是实测：在每个 pCPU 的栈上预先刷满固定花纹，跑完整个 Linux 门禁（两个 Linux VM、DM、SMMU、直通、SR-IOV），最深只用到约 1.3 KB（pCPU0 1344 字节，其余 1312–1328 字节）。12 KB 约是 9 倍余量；超出时会撞到保护页报错，不会无声写坏别的栈。

## 设计

- 栈改放在链接脚本新加的 `.stacks` 段（NOLOAD，4 KB 对齐，在 `.bss` 之后）：`hv_stacks` 起 `NR_CPUS` 个槽，每槽 `EL2_STACK_SLOT`（16 KB）= 4 KB 保护页 + 12 KB 栈，pCPU n 的栈顶是 `hv_stacks + (n + 1) * EL2_STACK_SLOT`。
  - pCPU0 用槽 0 作启动栈，原来空着的 secondary 槽 0 和单独的 16 KB 启动栈都省掉了：每种构型都比 develop 小 16 KB（4 个 pCPU 64 KB 对原来 80 KB，8 个 pCPU 128 KB 对 144 KB）。
  - 实测 `__stack_top`（上限 0x40200000）：QEMU `linux_smmu` 0x401fc000，`linux` 0x401e4000，`svm` 0x401d1000，`svm_smmu` 0x401f3000；RK3588 `svm` 0x401e6000，`linux` 0x401f9000。
  - 不放 `.bss`：`head.S` 清 `.bss` 时启动栈正在用。
  - 常量放在 `el2_pt.h`，用 `__ASSEMBLER__` 隔开，`head.S`、C 与 host 测试共用一份。
- `el2_pt_image_page` 对保护页返回 0（无效）；`el2_pt_stack_guard(img, va)` 返回保护页属于哪个 pCPU，否则 -1。两者都是纯算术，host 测试覆盖。
- `panic_vector`：用 `TPIDR_EL2` 算出 pCPU 号（超出范围、`TPIDR_EL2` 还没设时取 0），把 `sp` 重置到本 pCPU 栈顶，再调 C 的 `el2_panic(esr, elr, far, sp)`。panic 不返回，栈上原有的帧都已作废，所以无条件重置，不另占内存，也不需要 Linux 那种在向量入口判断是否溢出的写法。
- `el2_panic`：数据 abort（`EC_DABT_CUR`，ESR[31:26] = 0x25）且 FAR 落在某个保护页时，先打印 `[hv] EL2 stack overflow: pCPUn FAR=… SP=…`，然后照旧打印 `!VEC ESR=… ELR=…`（各测试按这个前缀匹配）。

设计模式：没有新增结构；保护页沿用 `el2_pt` 已有的“按页算描述符”函数，panic 仍是原来的向量入口。

## 验证

- host：`el2_pt_test` 新增 `guard_case`，覆盖保护页无效、相邻栈页与 `.bss` 末页有效、`el2_pt_stack_guard` 的命中与边界（31 条断言）。
- QEMU `test-qemu-wx`：
  - 探针 0（每次启动都跑的非致命检查）加一位：本 pCPU 栈的保护页 `AT S1E2R` 不可读（0x80）。
  - 新增致命探针 5：EL2 里递归（每帧 256 字节）直到栈溢出，期望 `[hv] EL2 stack overflow: pCPU0` 与 `!VEC ESR=0x96000047`（L3 写 translation fault）。
- 变异（`HV_NR_CPUS=4` 直接跑探针 5）：
  - 保护页仍映射：host 测试 FAIL，探针 0 报 `FAIL (0x80)`，探针 5 没有溢出那一行。
  - `panic_vector` 不换栈：`SVM: wx fatal probe` 之后串口再无输出（develop 上就是这样）。
- 关卡② 第一轮 CHANGES REQUIRED：B1（RK3588 / QEMU `test-linux` 镜像超出上限，见上文）、M1（spec 的尺寸说法错）、m1（EC 比较要屏蔽 ESR 高位，改为 `EC_DABT_CUR`）、m2（`EL2_STACK_SLOT` 改由 `EL2_STACK_SIZE` 推出）、m3（见“不做”），全部已改。六项门禁与复审结果见 Jira 评论。

## 不做

- x86 的栈保护页：x86 后端另有自己的栈布局，不在本片。
- `el2_panic` 里再 fault：`panic_vector` 每次都从同一个栈顶重来，会反复打印而不是挂住；比原来的无声挂住好，不另处理。
- 中断栈与任务栈分离、按需扩栈：EL2 只有这一种栈，没有需求。
- 常驻的栈用量统计（shell 命令或门禁断言）：本片只做一次性测量；以后 EL2 调用链明显变深（例如引入递归解析）时再加。
- `printk` 锁：溢出时若正持有打印锁，panic 会卡在锁上（与原来一样）。
