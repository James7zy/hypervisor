# HV-025b io_req 共享页映射与 GPA 暴露：切片报告

> 日期：2026-11-28。分支 `feature/hv025b-io-req-page`，合入 `dev`。
> Linear [H-147](https://linear.app/jamestam/issue/H-147/hv-025-io-req-共享页与-slot-状态机)。
> 设计：[spec](../superpowers/specs/2026-11-28-hv025b-io-req-page-design.md)；
> 计划：[plan](../superpowers/plans/2026-11-28-hv025b-io-req-page.md)。

## 交付

- **提交**
  - `1b70886`（唯一 test 提交）：host 页注册表/hypercall 用例、dual SVM `ioreq`
    场景、`HC_VERSION` 0.3 期望；RED（`io_req_pages_init` 未定义）。
  - `96ce725`（GREEN）：生产实现。
  - 本 doc 提交：spec/plan/report/devlog。
- **页**：`io_req.c` 内 8 张静态 `struct io_req_page`（4 KB 对齐），`vm_init` 在
  任何 guest 运行前把前 `NR_VMS` 张初始化为全 `FREE`。
- **映射**：Service VM（`vm[0]`）的 Stage-2 在 PL011 2 MB 洞里把每张页映射到
  `BOARD_IO_REQ_IPA + id * 4 KB`（`0x09100000`、`0x09101000`），Normal WB、RW、XN；
  映射放在 `CONFIG_SVM_S2PERM` fixture 之后、`stage2_flush_vm` 之前。
- **hypercall**：`HC_IO_REQ_PAGE = 0x87000200`（module IO），仅 Service VM；`a1` 是目标
  vmid，返回 Service VM 地址空间里的 IPA；非法/未注册目标 `HC_ENODEV`，非 Service VM
  `HC_EPERM`。`HC_VERSION` 升到 0.3。

```mermaid
sequenceDiagram
    participant S as Service VM
    participant H as hypercall_dispatch
    participant P as io_req_pages[]
    S->>H: HVC HC_IO_REQ_PAGE(vmid)
    H->>P: io_req_page_get(vmid)
    H-->>S: x1 = 0x09100000 + vmid*0x1000
    S->>P: 读 slot.processed / 写 reqs.mmio
```

## 关卡①（架构师）

结论 **APPROVE_WITH_CHANGES**。两个阻塞项已修：

1. 映射位置从 `stage2_build` 之后改到 `CONFIG_SVM_S2PERM` fixture 之后；fixture 会重跑
   `check_table`/`check_leaves`，提前映射会让 PL011 L2 下出现 L3 页并改变 `dev_bytes`。
2. host 链接：`HOST_HCALL_SRCS`、`HOST_PAUSE_CONFIRMATION_SRCS`（评审后追加
   `HOST_SCHED_SRCS`）补 `io_req.c`，否则 `--gc-sections` 保留 hypercall 表后缺符号。

非阻塞项也已落：NULL 页返回 `S2_EINVAL`；host 覆盖新调用；E2 事实改为 EL2 L1[1]；
`wait_ms` 在用例内自带；`test-qemu-ioreq` 固定 dual profile。

## 门禁（待验 commit 96ce725）

- `make host-test` exit 0：`io_req PASS (158 assertions)`、`hypercall PASS (68 assertions)`，
  其余 host 套件全 PASS。
- `make test` exit 0：**26 组 ALL PASS**；新增
  `PASS: 'IOREQ: vm0 page0 rc=0'` / `page1` / `stride ok` / `slots free` / `rw ok` /
  `bad vmid rc=-4` / `vm1 page0 rc=-2` / `page1 rc=-2` / 两条
  `SVM HVC: done (x1=0x0|0x100)`；`HCALL: vm0/vm1 version 0.3`。唯一 FAIL 是既有的
  `pause_fault` 预期受控红（ADR-0009）。
- `make test-linux` exit 0：`Linux XVM PASS`。
- `check-arch-boundary`：`PASS: arch boundary holds`（`make test` 内）。
- x86 stub、check-offsets：随 `make test` 通过。

## 关卡②（独立测试专家）

在待验 commit `96ce725` 上独立复跑，结论 **APPROVE_WITH_FINDINGS**（无阻塞）：

- `make host-test` exit 0：`io_req PASS (158 assertions)`、`hypercall PASS (68 assertions)`。
- `make test` exit 0：26 组场景通过；`ioreq` 10 条 PASS；`hcall` 0.3；唯一 FAIL 是
  `pause_fault` 预期受控红。
- `make test-linux` exit 0：`Linux XVM PASS`；`check-arch-boundary` PASS。
- ELF 证据：`io_req_pages` 在 `0x4008c000`（4 KB 对齐），在 EL2 identity 窗口内，
  与 `s2_root`/`s2_pool_mem` 不重叠。
- 假阳性分析：页未映射时访问会 translation fault → 无 MMIO region → park，Service VM
  不会打印 `slots free`/`rw ok`，因此 QEMU 通过证明映射存在。

非阻塞发现（记录为覆盖缺口）：

1. Normal-WB/XN 属性只靠代码检查，未做运行时区分（Device 映射也能通过该用例）。
2. 用户 VM “不能访问页”只验证了 hypercall 拒绝，未实际解引用该 IPA。
3. `ipa1` 只校验了步长，未读其内容；宿主测试与数组布局补足。
4. 映射用索引 `i`、hypercall 用 `target->id`，当前 `id == index` 才一致，属潜在耦合。
5. 计划里 RED 写成编译失败，实际是链接失败（文档措辞，已在下文修正）。

## 已知缺口 / 风险

- **唤醒未做**：`completion_polling` 仍只是字段；vCPU 阻塞/完成唤醒要等 HV-023b 有真实
  等待点。
- **转发未做**：未命中设备的 MMIO 仍 fail-closed（HV-023b）。
- **Linux DM**：将来必须用 Normal 映射访问该 IPA（`memremap` WB），不能用默认 Device
  `ioremap`，否则 Stage-1/Stage-2 属性冲突。本片不实现 DM。
- IPA 位于 PL011 2 MB 洞里，是保留窗口；洞内其余地址访问仍 fault 并 park。
- 每例只跑一次；并发正确性靠审查与后续 HSM/DM 场景。
- 关卡②的覆盖缺口：属性未做运行时区分；用户 VM 未实际解引用该 IPA；`ipa1` 内容未读；
  映射索引与 `target->id` 的耦合仅靠 `id == index` 成立。均不阻塞本片。

## 下一步

HV-023b：把未注册设备的 MMIO fault 转成 `io_req_publish`，Service VM 处理完后回填
寄存器；同一片接 vCPU 等待/唤醒。之后 HSM-007 与 DM-010 接真实消费者。
