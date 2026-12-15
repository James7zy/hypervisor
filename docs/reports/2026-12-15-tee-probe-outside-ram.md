# OP-TEE 中介层拒绝 RAM 窗口外的已映射页：QEMU 探针，切片报告

> 日期：2026-12-15。OP-TEE 中介层（Jira HV-34，ARM，QEMU）。补 [TEE 客户端 RAM 报告](2026-12-15-tee-client-ram-pinned.md)的已知缺口“中介层的窗口限定没有直接测试”。设计见 [spec](../superpowers/specs/2026-12-15-tee-probe-outside-ram.md)。只有测试提交。

## 为什么要做

- `5dcbcd09` 让 `optee_ram_pa` 只收 VM 的 RAM 窗口（`mem_base/mem_size`）里的页，但没有测试：删掉这条限定，所有门禁照样通过。
- SVM `tee` case 原有的越界探针用的都是 Stage-2 **没有映射**的地址，它们在 `s2_lookup_ram` 就被拒了，碰不到窗口检查。

## 改了什么

| commit | 内容 |
|---|---|
| `ec0d4dd9` | `tests/svm/cases/tee.c` 的 `_start` 加两个探针，`tests/svm/expect/tee.txt` 加两行（共 21 行）。2 个文件，+15/-2。 |

- **用的页**：VM0 自己的 io_req 页 `0x09100000`。stage2.c:178-182 把它以 RW、Normal-WB、XN 映射进 Service VM 的 Stage-2，能过 `s2_lookup_ram`，但不在 RAM 窗口（`0x40200000` + 2 MB）里。它是 hypervisor 的内存，不需要为测试新增映射。其他候选不合适：设备窗口是 Device 内存，svm profile 没有 peer 窗口。
- **两个探针**（只在 `tee` case，`tee_clients` 不受影响）：
    - CALL_WITH_ARG 的参数指向 io_req 页（`optee_copy` 路径）→ `EBADADDR`；
    - REGISTER_SHM 页列表的一个条目指向 io_req 页（`xlate_list` 路径）→ `EBADADDR`，且返回字仍是 `0xFFFFFFFF`。
- **没有这条限定会怎样**：普通 QEMU 下两次调用会被转发，回 NOT_SUPPORTED；在 OP-TEE 下，页列表会把 hypervisor 的页登记成共享内存，参数调用会把结果写回 io_req 页。

```mermaid
sequenceDiagram
    participant G as SVM tee case（VM0）
    participant M as optee_med
    participant P as arm64 optee_ram_pa
    participant T as OP-TEE
    G->>M: CALL_WITH_ARG(0x09100000) / 页列表条目 0x09100000
    M->>P: 翻译 IPA
    P->>P: 不在 [mem_base, mem_base+mem_size) 内
    P-->>M: -1（不再查 Stage-2）
    M-->>G: EBADADDR
    Note over T: 什么都没收到
```

### 设计模式

- 不新增结构：沿用 `tee` case 已有的 `check()` / `call()` / `register_shm()` 与 expect 文件。

## 验证

- **QEMU 上观察到的 RED**：在一份临时副本里只撤掉 `optee_ram_pa` 的窗口检查，跑 `optee-check tee`（flash.bin）。日志 `optee-tee-RED.log` 恰好在两个新探针处各打一次 `SVM: CHECK FAILED`，两行新期望都没有出现：

```
SVM: tee: CALL_WITH_ARG outside RAM: EBADADDR
SVM: CHECK FAILED
SVM: tee: CALL_WITH_ARG across a page: EBADADDR
...
SVM: tee: page list naming the page past our RAM: EBADADDR
SVM: CHECK FAILED
SVM: tee: second list page in the hypervisor: EBADADDR
```

- **GREEN**（`ec0d4dd9`，`optee.sum`）：

```
head ec0d4dd9+RED(window check removed) optee tee rc=0 time=118s
head ec0d4dd9 optee tee rc=0 time=117s
head ec0d4dd9 optee tee_clients rc=0 time=99s
```

  - `tee`：21 行期望全部出现，包括 `SVM: tee: CALL_WITH_ARG on our io_req page: EBADADDR` 与 `SVM: tee: page list naming our io_req page: EBADADDR`；没有禁止行。
  - `tee_clients`：20 项 PASS，`ALL PASS`。
- **RED 那一行的 rc=0 是仓库外工具的缺陷，已修**：`hv-artifacts/remote-gate/optee-run.sh` 对 `CASE=tee` 不跑 `check_svm_output`，所以 RED 也报 rc 0。现在强制检查（旧版留作 `optee-run.sh.pre-teeexpect`），离线复核：GREEN 日志得 rc 0，RED 日志得 rc 1。上面 RED 的判断依据是日志内容，不是 rc。

### 关卡② 证据

日志在 gate 日志目录 `hv-artifacts/rk3588-gates/teeprobe/`（`sum`、各项 `*.log`、`optee-*.log`、`pins.log`）。候选 `ec0d4dd9`，8 项全部 rc=0：

```
head ec0d4dd9 make test-linux rc=0 time=343s
head ec0d4dd9 make host-test rc=0 time=40s
head ec0d4dd9 make test rc=0 time=798s
head ec0d4dd9 make test-x86 (svm) rc=0 time=111s
head ec0d4dd9 make X86=vmx test-x86 rc=0 time=111s
head ec0d4dd9 rk3588 build rc=0 time=6s
head ec0d4dd9 make test-x86-dm (svm) rc=0 time=99s
head ec0d4dd9 make X86=vmx test-x86-dm rc=0 time=47s
```

- `make test` 在普通 QEMU 下也跑 `tee` 场景，`test.log` 里两行新期望都是 PASS。
- 不改 hypervisor、DM、HSM，gate 镜像没有变化。

## 独立审查

PASS，两个 nit，均接受：

- **nit 1**：`IO_REQ_IPA` 是从 board.h 抄来的常量，与 `UART_PA`、`RAM_END` 同一做法。`BOARD_IO_REQ_IPA` 一旦移动，探针会悄悄打到一个未映射的页，退化成原有的那类探针。
- **nit 2**：CALL_WITH_ARG 探针依赖 io_req 槽 0 的第 7 个字为 0；页列表探针不依赖它，所以这条限定仍有覆盖。

## 墙钟

- 08:08 上一片文档提交 `cab08e2f` 之后开始：08:10 测试提交 `ec0d4dd9`；08:13 RED 日志，08:16–08:17 GREEN 的两个 OP-TEE case；关卡② 到约 08:43；本文档约 08:45。总共约 40 分钟，在 spec 的半天时间盒内。

## 已知缺口

- **探针地址与 board.h 没有绑定**（审查 nit 1）。
- **BAR2 与 Linux 侧 peer 窗口没有探针**：需要内核模块构造页列表，成本高；它们走的是同一条窗口检查。
- **RK3588 没有验证**：板上没有刷 OP-TEE（由用户决定）。
