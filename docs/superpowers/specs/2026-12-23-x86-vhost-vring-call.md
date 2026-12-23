# virtio-pci MSI-X 第 2 片：eventfd 设备（vhost-net、vhost-vsock）也走 MSI-X（先做范围调查）

状态：完成（结果见文末）。Jira：HV-5。前一片：2026-12-22-x86-virtio-msix（d11f9ba9）。

## 背景

- 第 1 片只给没有 eventfd 的设备提供了 MSI-X。eventfd 设备继续用 INTx，原因在 `virtio_pci.c` attach 时的 `ponytail:` 注释：
  - `vhost.c:14-21` 里 vhost 每个设备只有一个 call eventfd（`v->call`），`vhost_call` 收到信号后固定走 `vq_interrupt(&queues[0])`；
  - 用 MSI-X 时，每个队列有各自的向量，只发 vq0 的向量会漏掉其他队列的完成通知。
- eventfd 设备在 `virtio_pci.c:110` 附近还把 HSM 的 LEVEL irqfd 绑在 INTx 的 virq 上，这条路径同样需要弄清楚。
- `vhost.c` 是 ARM（virtio-mmio）和 x86 共用的。改它会改变 arm64 的 hyper-dm，arm64 那边也要换镜像、跑门禁。

## 先要回答的问题（交给 RED 调查）

1. **每个 vring 一个 call fd**：
   - `VHOST_SET_VRING_CALL` 每个 vring 用自己的 eventfd，`vhost_call` 按 vring 通知对应的队列。
   - 这对 virtio-mmio（ARM）的行为有没有影响？那边只有一个中断，ISR 的语义也不变。
   - 参考 ACRN 的 `devicemodel/hw/pci/virtio/vhost.c`。
2. **eventfd 设备的 irqfd 路径**（virtio_pci.c:100-140）：
   - LEVEL irqfd 是做什么用的，谁会 signal 它；
   - 在 MSI-X 模式下应该怎么处理：不绑、不用，还是需要一个 MSI 版本的 irqfd（HSM 不支持）。
3. **最小的第 2 片**：
   - 能不能做到只改 DM，不改 hsm.ko 和 hypervisor；
   - 是否需要两边都换镜像（x86 initramfs、arm64 initramfs）；
   - 如果把改动限制在 x86，例如只在 virtio-pci 打开 MSI-X 时才用每个 vring 的 call fd，就能让 arm64 的 DM 逐字节不变。值不值得？哪种更简单、更正确？
4. **gate 能看到什么**：
   - vhost VM2 打开 `--virtio-msix` 之后，NIC 和 vsock 应该出现 PCI-MSIX 行；
   - vsock 的 event vq 没有 callback，会拿到 NO_VECTOR，这是正常的；
   - 现有 INTx 的断言要怎么改。
5. **要不要把默认改成 MSI-X**：这一片只评估影响，不改默认。

## 调查结论与决定（2026-12-23）

调查报告：rk3588-gates/xvcall/red/scope.md。

**决定：选方案 A。**
- vhost 改成每个 vring 一个 call eventfd，ARM 和 x86 共用这份代码；同时去掉第 1 片里不给 eventfd 设备 MSI-X 的那个 guard。
- 不选 B 的原因：vhost.c 在两个 DM 的 `DM_CORE_SRCS` 里，B 要在共用代码里加 `#ifndef` 分支，两种构建还都要有 host 测试。B 只省一次常规换镜像，正确性上没有任何好处。

**改动范围**
1. vhost.h / vhost.c：
   - `call[VHOST_MAX_VQS]`；
   - 每个 vring 用自己的 eventfd，各自 `dm_add_fd`，回调只中断自己的队列，并且保留 `running` 检查；
   - `SET_VRING_CALL {q, call[q]}`。
2. virtio_pci.c：去掉 `!w->eventfds` 这个排除条件，以及它的 `ponytail:` 注释。
3. dm.c：`DM_FD_SOURCES` 从 17 改成 19，并更新它的计数注释。不加的话，一个 VM 同时有 vhost-net 和 vhost-vsock 时会拿到 -ENOSPC。
4. LEVEL irqfd 继续注册，作为 INTx 的后备：MSI-X 下 `pci_notify` 不拉 INTx，这个 irqfd 就不会用到。
5. hsm.ko 和 hypervisor 都不用改。

**ARM 上的影响**
- `mmio_notify` 不看是哪个 vq。两个 vring 同时完成时，原来合并成一个脉冲，现在可能变成两个。ISR 的语义不变，功能上没有变化。
- arm64 的 vhost VM2 gate 只断言计数 > 0，所以要跑 test-linux 确认。

**spec 更正**
- vsock 的 event vq 不会拿到 NO_VECTOR：Linux 给 vsock 的 3 个 vq 都设了 callback，所以总共要 4 个向量，正好等于 nvq+1。

**gate 怎么改**
- 第一个 VM2：IO-APIC 的行变成空集，`msix_ok` 检查 virtio0 到 virtio2，NIC 的计数增长改看 MSI-X 的合计。
- `eventfds_check`：MSI-X 下改成要求 HSM 在 19 号线上注入次数为 0、irqfd 计数为 0，再加上看 MSI-X 行。不新增 `msi N` 字段，因为那行 printf 是两边共用的，加了 arm64 的日志也会变。
- vhost VM2 的 NIC（19）、vsock 的 GSI 16，以及 vsock 计数检查，都改成看 MSI-X 行。

**换镜像**
- x86 和 arm64 的 initramfs 都要换 DM，各自留 `*.pre-xvcall` 备份。
- 门禁跑：test-x86-dm（svm/vmx）、test-x86-linux、arm64 的 test-linux（vhost VM2）。

**默认改成 MSI-X**
- 这一片之后，代码上只要改一行，再加一个仿 ACRN 的关闭开关。代价是 INTx 断言要改动，规模和第 1 片相当。
- 另开一个小切片做，不放在这一片里。

**设计模式**：没有引入新的结构，只是把单个 call fd 换成按 vring 分开的数组，回调按 vq 分派。

## RED 修正（test dd499b02）

- **host 测试**：
  - virtio_vhost_test 里，每个 vring 有自己的 call fd，并且只中断自己的队列。观察手段是 `-Wl,--wrap=vq_interrupt`，Makefile 里加了一行。
  - 停止之后来的信号、reset 之后的陈旧信号都被丢弃。
  - virtio_pci_test 里，eventfd 设备现在也拿到 MSI-X capability，INTx 的 irqfd 照样保留。
  - dm_test 检查：19 个事件源都放得下，第 20 个返回 -ENOSPC。
- **gate**：
  - 第一个 VM2 上没有任何 IO-APIC virtio 行，virtio0 到 virtio2 都走 MSI-X。
  - `eventfds_check` 改成要求 inj==[0]、irqfd 0。两个调用方都开着开关，原来的 INTx 分支没人再用，已经删掉。
  - vhost VM2 的 NIC 和 vsock 都改成看 MSI-X 行；vsock 有 config、rx、tx、event 四个向量。
- **地址变化**：NIC 多了一个 BAR1（c0014000），所以 vsock 的 BAR4 移到 c0018000，门铃地址变成 0xc001b000/4/8。
- arm64 的 run_linux_xvm_test 和 run_x86_linux_test 都不用改。
- **develop 上的失败**：
  - virtio_vhost 有 8 行失败，virtio_pci 在 :780 失败，dm 在 :315 失败；
  - D 上用 develop 的镜像跑 svm 的新 gate，rc=2：NIC 没有 BAR1。
- **原型**：
  - host-test 全部通过；
  - 候选镜像：x86 d74601f1，arm64 07de38ad，都只换了 DM。arm64 的 DM 在 initramfs 顶层，路径是 `hyper-dm`。
  - D 上 svm 的 test-x86-dm 通过：NIC 走 MSI-X，计数 0 → 84；vhost NIC 0 → 80；vsock 有 4 个向量，计数 19；irqfd 0。arm64 的 test-linux 也通过。
- GREEN 还要更新 `DM_FD_SOURCES` 的计数注释。

## 结果

- **提交**（基于 develop `0368d969`）：
  - **feat `be3405fe`**：
    - `vhost.h` / `vhost.c`：每个 ring 一个 `call[q]`，回调参数是 `struct vhost_ring {v, q}`，`vhost_call` 只中断 `queues[r->q]`，保留 `running` 检查。
    - `virtio_pci.c`：去掉 eventfd 设备的排除条件，同时改正 `pci_kick_fd` 上面那段过时的注释（审查 N4）。
    - `dm.c`：`DM_FD_SOURCES` 从 17 改成 19，计数注释按项列出：18，加上一个 vhost NIC 再多 1，共 19。
    - 和原型相比有两处不同：`call[]` 用循环初始化成 −1；`dm_add_fd` 失败时先 `close` 那个 fd，再返回 −ENOSPC。
    - 这次提交是从 `9c298790` 改过来的，两者只差 `virtio_pci.c` 里的那段注释。
  - **DM 二进制**：arm64 hyper-dm 从 `b4bfff70` 变为 `0e1c8f10`，hyper-dm-x86 从 `f80916c7` 变为 `3aac544f`。
    - 出处：`gate/feat-alone.log`；`gate/r2/pins.log`（`build/dmchk`）；`cand2/` 里的两个 DM。
    - 注释并入前后，DM 逐字节相同。
  - **test `256ff3a1`**：host 测试（`virtio_vhost_test.c`、`virtio_pci_test.c`、`dm_test.c`，以及 Makefile 里的 `--wrap=vq_interrupt`）、`run_x86_dm_test.py`，以及两个 pin。
    - x86 initramfs：`0182f7a3` → `1f7e3896`；
    - arm64 initramfs：`268c2e5c` → `6535c410`。
    - 本机 `hv-artifacts/x86-linux-gate/initramfs.cpio.gz` 是 `1f7e3896`，`/tmp/initramfs.cpio.gz` 是 `6535c410`。
    - 备份在 `archive/linux-gate-backup/`：`x86-initramfs.cpio.gz.pre-xvcall` 是 `0182f7a3`，`initramfs.pre-xvcall.cpio.gz` 是 `268c2e5c`。D 上的备份没有核对。
  - **测试提交的演变**：
    - `dd499b02`：RED，在 develop 上；
    - `f08faefd`：改基到 `9c298790` 上；
    - `55b2008f`：加上两个 pin，主门禁在这里跑；
    - `256ff3a1`：改基到 `be3405fe`，并加上按队列的断言 `msix_vec(pi, "virtio2", "output.0") > 0` 及其自检。
- **RED**（`rk3588-gates/xvcall/red/`）：
  - `develop-host-fail.txt`：virtio_vhost 有 8 行 FAIL（342、388、408、284 ×3、561、579），virtio_pci 在 :780，dm 在 :315。
  - `develop-svm-test-x86-dm.log`：rc=2。
  - 候选镜像（`cand-SHA256SUMS`）：x86 `d74601f1`，arm64 `07de38ad`。
  - `cand-svm-test-x86-dm.log`：`NIC MSI-X 0 -> 80`，vsock 的 MSI-X 计数是 19，`0 irqfd interrupts`，`x86 DM PASS`。
- **GREEN**（`hv-artifacts/xvcall/cand2/`）：
  - pin 是 x86 bzImage `e3b64320` 加 initramfs `1f7e3896`，arm64 Image `b18aec3a` 加 initramfs `6535c410`；DM 是 `3aac544f` / `0e1c8f10`。
  - `smoke-svm-test-x86-dm.log`：`x86 DM PASS`；`smoke-arm64-test-linux.log`：`Linux XVM PASS`。
- **审查**：PASS，有 nit。以下据协调者转述：
  - fd 的生命周期、下标边界和指针的稳定性都没问题；`DM_FD_SOURCES` 的算术对，18 加 1 等于 19，和提交里的注释一致。
  - arm64 那边变的只是共用的 vhost 和 dm 代码。
  - 11 个变异全部被杀。
  - **M1**（记为已知缺口）：x86 vhost 走 INTx（也就是默认情况）已经没有 gate 覆盖了。还在走 INTx 的 eventfd 设备，只剩 xlin 里的 virtio-rng。留到「默认改成 MSI-X」那一片再定。
  - **N1**：初始化失败路径的变异存活，无害。
  - **N2**：gate 没有检查「按 ring 分派」。现在已经由 gate 阶段发现、补上的按队列断言关掉。
  - **N3**：ARM 上可能出现的两次脉冲没有功能影响。
  - **N4**：过时的注释已经改正。
- **门禁**：
  - **主门禁**（`gate/sum`，`55b2008f`）：

```
head 55b2008f make X86=vmx test-x86-dm rc=0 time=214s [on-D-s1]
head 55b2008f make test-x86-dm rc=0 time=416s [on-D-s0]
head 55b2008f make X86=vmx test-x86-dm rc=0 time=219s [on-D-s1]
head 55b2008f make test-x86-dm rc=0 time=419s [on-D-s0]
head 55b2008f make X86=vmx test-x86-linux rc=0 time=190s [on-D-s1]
head 55b2008f make test-x86-linux rc=0 time=341s [on-D-s0]
head 55b2008f make test-linux rc=0 time=373s [on-D-s0]
head 55b2008f make test-linux rc=0 time=364s [on-D-s1]
head 55b2008f optee-check dm_tee rc=1 time=35s [on-D-s1]
BASELINE develop 0368d969 optee-check dm_tee rc=1 time=54s [optee-check: D slot 1, Music/hv-artifact]
BASELINE old 5c0da09e (last 12-15 PASS) optee-check dm_tee rc=1 time=56s
head 55b2008f make test rc=0 time=850s [on-D-s0]
MUTANT A (vhost call always queue 0) make test-x86-dm (svm) rc=0 time=440s [on-D-s1]
head 55b2008f make test-soak rc=0 time=1817s [on-D-s0]
head 55b2008f done
```

  - **r2**（`gate/r2/sum`，`256ff3a1`）：

```
head 256ff3a1 make X86=vmx test-x86-dm rc=0 time=220s [on-D-s1]
head 256ff3a1 make test-x86-dm rc=0 time=414s [on-D-s0]
MUTANT A (vhost call always queue 0) make test-x86-dm (svm) rc=2 time=160s [on-D-s0]
head 256ff3a1 done
```

  - **DM gate 的计数**，取自各日志的计数行：

    | 运行 | console/disk/NIC 的 MSI-X（0/1/0 →） | vhost-net NIC 的 MSI-X（两次启动） | vsock 的 MSI-X | 结果 |
    |---|---|---|---|---|
    | svm x86dm-1 | 2/65/66 | 0 → 82，0 → 61 | 14 | PASS |
    | svm x86dm-2 | 2/65/57 | 0 → 81，0 → 50 | 12 | PASS |
    | vmx vmxdm-1 | 2/63/47 | 0 → 52，0 → 37 | 23 | PASS |
    | vmx vmxdm-2 | 2/67/56 | 0 → 58，0 → 38 | 20 | PASS |
    | r2 svm | 2/66/71 | 0 → 75，0 → 47 | 21 | PASS |
    | r2 vmx | 2/66/72 | 0 → 55，0 → 40 | 19 | PASS |
    | 变异 A，主门禁 svm | 2/67/68 | 0 → 66，0 → 49 | 15 | PASS（存活） |
    | 变异 A，r2 svm | 2/67/66 | — | — | rc=2，`AssertionError`（`virtio2-output.0` 两个 CPU 上都是 0） |

    - 每次运行的 vsock 行都是 `DM: 2 event-queue kicks, 0 irqfd interrupts`。
    - 第一个 VM2 的 `net notify … irqfd 0`。
  - **xlin**：svm 和 vmx 都 PASS。
    - rng 仍然走 INTx 的 LEVEL irqfd：svm `ioeventfd 1611 irqfd 1611`，vmx `16972 / 16972`。
    - GSI 17 上共享的那一行仍然是 `nothing unhandled`。
  - **arm64 test-linux ×2**：都是 `Linux XVM PASS`。vhost-net 那一行是 `raised 16 interrupts`，vhost-vsock 64 KiB 双向回显。
  - **`make test`**：728 条 `PASS:`，`ALL PASS`。
  - **soak**：`SOAK PASS seconds=1801 samples=30`。
  - **`pins.log`**：40 条镜像校验全部 OK。
  - **本机检查**（`gate/sum.local`）：host-test rc=0（98 条 PASS、0 条 FAIL；`virtio_vhost PASS (485 assertions)`、`virtio_pci PASS (416 assertions)`、`dm PASS (74 assertions)`）；三个 parser 的自检 PASS。
    - 只有 feat（`feat-alone.log`）时：能构建，DM 是 `0e1c8f10` / `3aac544f`；host-test rc=2，旧测试在 `virtio_vhost_test.c:345` 失败，这是预期的。
  - `r2/local.sum`：host-test rc=0，san=0，fail=0；两个提交的 commit-msg 检查都 rc=0。
  - 「hypervisor 二进制的 sha 不变」据协调者转述：这次的门禁目录里没有 `stub-sha.txt`。
  - **变异 A**（vhost 的完成通知总是发给 queue 0）：
    - 主门禁上存活，因为那时只看合计；
    - host 测试杀掉了它（`mutA-host-test.log`：`virtio_vhost_test.c:408`、`:284`）；
    - 加了按队列的断言之后，r2 的 svm DM gate 也杀掉了它（rc=2，`virtio2-output.0` 为 0）。
  - **变异 B**（`DM_FD_SOURCES` 改回 17）：host 测试杀掉了它（`mutB-host-test.log`：`dm_test.c:315`）。
  - **dm_tee**（2026-12-23 补，`rk3588-gates/tee/`）：在 develop `425324f9`（已经合入本片）上用 `flash-g2.bin` 重跑，`optee-check dm_tee flash-g2.bin rc=0`，`dm_tee: PASS`。上面 `sum` 里 dm_tee 的 rc=1 是用错了固件（[spec](2026-12-23-optee-dmtee-firmware.md)）。
- **已知缺口**：
  - ~~**M1**：x86 vhost 走 INTx（默认）已经没有 gate 覆盖。~~
    - 2026-12-23 补：已关闭。默认改成 MSI-X 那一片在 DM gate 的 vhost VM2 里，用 `msi_bus=0` 在 guest 里切回 INTx，NIC 和 vsock 的 INTx 计数都在增长（[spec](2026-12-23-x86-virtio-msix-default.md)）。
  - ~~**OP-TEE 的 dm_tee 失败**：xtest `regression_1006` 报 `TEEC_ERROR_OUT_OF_MEMORY`（`regression_1000.c:626`）。~~
    - ~~在 develop `0368d969` 上，以及 12-15 还通过的 `5c0da09e` 上，都是同样的失败（`optee-dmtee-develop0368.log`、`optee-dmtee-old5c0da09e.log`），所以是环境问题，和本片无关。~~
    - ~~下一片做诊断。~~
    - **更正（2026-12-23）**：不是环境问题，是 gate 调用错了。三次失败都用了 4 个 guest 的 `flash.bin`（日志里 BL1 `Built : 11:38:50, Dec  9 2026`），而 dm_tee 一直是用 `flash-g2.bin` 跑的。换回 `flash-g2.bin` 重跑后 `dm_tee: PASS`（见上面「门禁」的补充，以及 [spec](2026-12-23-optee-dmtee-firmware.md)）。
  - 没有在 RK3588 板子上跑。
  - ~~默认仍然是 INTx。默认打开另做一片。~~ 2026-12-23 补：x86 virtio 已经默认走 MSI-X（[spec](2026-12-23-x86-virtio-msix-default.md)）。

