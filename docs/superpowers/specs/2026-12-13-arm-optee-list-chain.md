# ARM：OP-TEE 中介层跟随 NONCONTIG 页表页链

日期：2026-12-13 · 架构：ARM64 · 范围：`optee_med.c`、`optee_med.h`

- 来源：[CALL_WITH_ARG 影子](2026-12-09-arm-optee-call-with-arg.md) 的 `shortcut:`（HV-010/ARM-b（Jira HV-34））
- 风险：R3（信任边界：guest 提供的页表经中介翻译后交给安全世界，与上级 spec 同级）
- 时间盒：0.5 天
- 状态：已完成

## 背景与决定

OPTEE_MSG 的 NONCONTIG 内存参数由页表页描述：每页 511 个页地址，第 512 项是下一张页表页的地址。中介层原来只翻译一张页表页，缓冲区超过 511 页（2 MB）就整次调用以 `EBADADDR` 拒绝。Linux 的 OP-TEE 驱动（`optee_fill_pages_list`）对任意大小的注册内存都会建出页表链：客户端注册超过 2 MB 的缓冲区，或 tee-supplicant 经 `SHM_ALLOC` 为超过 2 MB 的 TA 分配内存时都会失败。

决定（2026-12-13）：中介层沿 guest 的页表链逐页翻译，为每张页表页建一张影子页表页，影子页之间用影子页的 PA 相连。链长上限 `OPTEE_LIST_PAGES` = 4（2044 页，约 8 MB）。每个调用槽的影子页由 2 张改为 1 + 4 张，VM 第一次 std call 时一次取齐，与原来一样。

## 设计

- `xlate_list(c, q, lists, p)`：`lists` 是调用槽的 4 张影子页表页。对每张页表页：拷入本页需要的 n（≤ 511）项，逐项检查页对齐且是该 VM 的 RAM，再译成 PA；还有剩余页时读 guest 页表页的第 512 项，要求页对齐（是否为 RAM 由下一轮的 `copy` 检查），并把影子页的第 512 项指向下一张影子页；最后一张的第 512 项为 0。超过上限的长度整次拒绝。
- `CALL_WITH_ARG` 的 NONCONTIG 参数与 `SHM_ALLOC` 的应答共用这条路径。
- 调用槽影子页数、VM 销毁时清零都跟着改为 1 + `OPTEE_LIST_PAGES`。
- guest 的 `buf_ptr`（第一张页表页的 IPA 加偏移）照旧在返回时写回，PA 不回流。

设计模式：沿用已有的影子翻译（代理），把单页翻译扩成按链迭代，不新增结构。

## 验证

- host：`optee_med_test` 新增 `std_chained`：600 页、两张页表页都满（1022 页）、四张都满（2044 页，上限）时影子链逐项是 PA、各张影子页在池中且互不相同、最后一张的 next 为 0、`buf_ptr` 不回流；下一张页表页是 UART、未页对齐、超出 IPA 时都以 `EBADADDR` 拒绝且不转发；2045 页（按长度或因偏移多出一页）与长度 `~0` 拒绝；四张链满、第四张的 next 指向 RAM、第 2045 页合法时也在读第五张之前拒绝（没有第五张影子页可写）。develop 上 FAIL（TDD 的红）。
- 变异：不链接下一张影子页、不检查 next 页对齐、总链到第二张影子页、去掉长度上限、去掉页数上限（会越过影子数组写到别的调用槽），host 都 FAIL。
- QEMU（无 OP-TEE，`test-qemu-tee`）：第二张页表页指向设备时 `EBADADDR`。
- QEMU + TF-A + OP-TEE（`optee-check.sh tee`）：600 页、两张页表页的缓冲区注册成功并注销；换回 develop 的中介层时该项 FAIL。
- 六项门禁在 aa0e35d9 全部 rc=0；`optee-check.sh tee_clients` 通过；xtest2（两个 Linux VM 同时跑 xtest）两边都是 138 个用例 3 个失败（1006、1008、1016），38901 个子项 4 个失败，没有新增失败（12-11 基线另有 1033，插件框架，与本片无关，这次通过）。
- gate-② 审查 PASS（按 R3）：4 条 minor 已改（长度上限与四张链的 host 用例、两处注释、风险等级与编号、多余空行）；改后只动了注释、测试与文档，重跑构建、host-test 与 `test-qemu-tee`。

## 补充验证（2026-12-14）：hypervisor 内存负例与四张页表页的真实链

只加测试，中介层不改。SVM 的 VM0 是 IPA = PA 的恒等映射（`0x40200000`，2 MB），hypervisor 映像就在它下面（PA
`0x40080000`）。所以 guest 写出的地址如果被当成 PA 直接转发，安全世界拿到的就是 hypervisor 自己的内存。`tee`
用例新增四条，plain QEMU（`test-qemu-tee`）与 TF-A + OP-TEE（`optee-check.sh tee`）都要求 `EBADADDR` 且 OP-TEE
没有写返回值：

- 页表项指向 hypervisor 映像；
- 页表项是 VM RAM 之后的第一页；
- 第二张页表页在 hypervisor 映像里；
- 2045 页的链（超过 4 张页表页）。

真实 OP-TEE 上再注册并注销一个 2044 页（四张页表页全满，约 8 MB）的缓冲区，成功。

变异测试：`optee_ram_pa` 把任何 DRAM 地址都当成恒等映射接受时，`test-qemu-tee` 只在新加的 hypervisor 映像与 RAM 之后一页这两条上失败（原有的设备那条照样通过）；去掉长度上限时只有 2045 页那条失败。

## 不做

- 超过 8 MB 的缓冲区：仍整次拒绝。需要时调大 `OPTEE_LIST_PAGES`（每个调用槽多一页）。
- 一次调用里多个 NONCONTIG 参数：Linux 的注册内存走 RMEM（按 cookie），只有 `REGISTER_SHM` 一个 NONCONTIG 参数。
- RK3588 未跑（未刷 OP-TEE）。
