# OP-TEE 中介层：用 QEMU 证明拒绝 RAM 窗口外"已映射"的页

日期：2026-12-15｜Jira：HV-34（ARM，QEMU）｜时间盒：半天

## 为什么

[TEE 客户端 RAM 报告](../../reports/2026-12-15-tee-client-ram-pinned.md) 留下的已接受缺口：
- `optee_ram_pa` 新加了一条限定：只接受 VM 的 RAM 窗口（`mem_base/mem_size`）里的页。
- 这条限定没有任何测试。把它删掉，所有门禁照样通过。
- 原因是 SVM `tee` case 现有的越界探测只用了**没有映射**的地址，这类地址在加这条限定之前就已经被拒。

## 做（候选，RED 审计后定）

在 SVM `tee` case（tests/svm/cases/tee.c）里加一个探测：把一个**已映射、RW、Normal-WB、但在 RAM 窗口外**的页交给中介层，例如放进 CALL_WITH_ARG 的参数，或者页列表的条目里。期望结果：
- 回 EBADADDR；
- secure 侧没有登记任何东西。

**需要审计**，判断 SVM Service VM 的 Stage-2 里有没有这样的页：
- io_req 页（0x09100000）？
- 别的共享页？

能不能找到这样的页，决定这片做不做得成。找不到就停下，写明原因；**不为了测试去新增映射**，除非现有的测试钩子本来就支持。

## 不做

- Linux 侧的 peer 窗口和 BAR2 探测：需要内核模块构造页列表，成本高。

## 验收

1. RED：
    - 去掉这条限定（让 `optee_ram_pa` 跳过窗口检查），新探测必须失败；
    - 恢复限定后通过。
2. `optee-check.sh tee` 通过，tee_clients 回归通过。
3. 全量关卡②。

## RED 之后补定
- **找到的页**：VM0 自己的 io_req 页（`0x09100000`）。
    - 它的属性是 RW、Normal-WB、XN（stage2.c:178-182）。
    - 能通过 `s2_lookup_ram` 的检查，但不在 RAM 窗口（0x40200000+2MB）里。
    - 它是 hypervisor 自己的内存。
- **其他候选都不合适**：
    - 设备窗口是 Device 内存；
    - svm profile 里没有 peer 窗口；
    - 不需要为了测试新增映射。
- **两个探测**（只放在 tee case 的 `_start` 里，tee_clients 不受影响）：
    - CALL_WITH_ARG 指向 io_req 页（走 `optee_copy` 路径），期望 EBADADDR；
    - 页列表条目指向 io_req 页（走 `xlate_list` 路径），期望 EBADADDR，并且 ret 仍是 0xFFFFFFFF。
- **没有限定会怎样**：
    - 普通 QEMU 下，两次调用都会被转发出去，回 NOT_SUPPORTED，于是出现 CHECK FAILED。
    - 在 OP-TEE 下：页列表探测会把 hypervisor 的页登记成共享内存；参数探测会把结果写回 io_req 页，覆盖 hypervisor 的内存。
- **只有测试提交，没有 feat**：限定由 `5dcbcd09` 引入，已在 develop（`cab08e2f`）上。
- **RED 要在 QEMU 上实际观察**：在一份临时副本里撤掉限定，跑 tee case，期望看到 `SVM: CHECK FAILED`。

### 最终提交

- test `ec0d4dd9`，在 develop `cab08e2f` 上；关卡② 在它上面跑。
