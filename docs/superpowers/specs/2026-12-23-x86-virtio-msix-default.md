# x86 virtio-pci 默认使用 MSI-X（第 3 片：先调查范围）

状态：完成（结果见文末）。Jira：HV-5。前两片：2026-12-22-x86-virtio-msix（d11f9ba9）、2026-12-23-x86-vhost-vring-call（425324f9）。

## 背景

- 前两片之后，`--virtio-msix` 已经覆盖所有 x86 virtio-pci 设备，包括 eventfd 和 vhost 设备。但默认仍然是 INTx。
- ACRN 的 virtio 默认用 MSI-X，`--virtio_msi` 可以把它关掉。
- 第 2 片审查的 M1 留了一个问题：x86 vhost 在 INTx 下已经没有 gate 覆盖了，要在这一片决定哪些 gate 保留 INTx 覆盖。

## 先要回答的问题（交给 RED 调查）

1. **开关怎么设计**：
   - 默认 MSI-X，再加一个关闭开关（例如 `--virtio-intx`，名字待定）；
   - `--virtio-msix` 是保留为不起作用的别名，还是删掉？哪些 gate 和脚本在用它？
   - arm64 不受影响。
2. **INTx 的覆盖放在哪里**。现在依赖 INTx 的检查有：
   - 共享 INTx 线的 VM2（`SHARE_DM`、run_x86_linux_test 里 GSI 17 上的 console 和 GPIO）；
   - rng 的 LEVEL irqfd，它是 VMX EOI-induced 退出的来源（`vid_exits_ok`）；
   - INTx 计数断言。
   - 每一处是改成显式加关闭开关，还是改成看 MSI-X？目标是同时保留 INTx 和 MSI-X 两边的覆盖，并补上 M1：至少有一个 vhost VM2 跑在 INTx 下。
3. **改动范围和 gate 的代价**：
   - 需要改哪些断言（run_x86_dm_test、run_x86_linux_test、self-test）；
   - 是否需要换镜像：DM 变了，x86 initramfs 要换；
   - arm64 的 DM 不变。
4. **风险**：
   - x86 Linux gate 的 Service VM（VM0、VM1）是 hypervisor 静态启动的，不经过 DM，不受影响，这一点要确认；
   - SR-IOV、直通和 ivshmem 不受影响，这一点也要确认。

## 调查结论与决定（2026-12-23）

调查报告：rk3588-gates/xmsixd/red/scope.md。

**决定**
1. **默认改成 MSI-X**，关闭开关叫 `--virtio-intx`。
   - 不用 ACRN 的 `--virtio_msi`：那个开关的意思是单向量 MSI，不是 INTx。
   - 只改 main.c，把调用改成 `virtio_pci_use_msix(!vintx)`。`virtio_pci.c` 里 `use_msix` 的静态默认值不动，这样 host 测试不用改。
   - 顺手修掉 `virtio_pci.h:52-54` 里过时的注释。
2. **`--virtio-msix` 直接删掉，不留别名。**
   - 用它的只有 run_x86_dm_test 和它的 self-test。
   - initramfs 的 /init 不启动 DM。
   - architecture-x86.md 要补一句说明。
3. **INTx 的覆盖**：
   - SHARE_DM 没有 virtio 设备，不受影响。
   - run_x86_linux_test 的两个 DM 都加 `--virtio-intx`：
     - 一个是 GSI 17 上 console 和 GPIO 共享 INTx 线的那个 VM2；
     - 另一个是 DM#1，它有 rng 的 LEVEL irqfd，是 VMX EOI-induced 退出的来源。MSI 是边沿触发，不会产生 exit 45，所以这个 DM 必须留在 INTx。
     - 加了开关之后，DM#1 的 BAR 布局也保持不变，ivshmem 的 BAR 不会移动。
   - **审查 M1（x86 vhost 在 INTx 下没有覆盖）**：不再多启动一个 VM2，而是在 vhost VM2 的 MSI-X 检查之后，在 guest 里切到 INTx：
     - 把 NIC 和 vsock 解绑；
     - 写 `msi_bus=0`；
     - 重新绑定，Linux 就退回 INTx。DM 这边走的路径和 `--virtio-intx` 一样，因为 `pci_notify` 只看 `msix.enabled`。
     - 然后断言 IO-APIC 19/16 的计数在增长、ping 3/3、vsock echo 通过，并且 `eventfds_check` 的 INTx 分支（`0 < inj <= irqfd`）恢复。
     - D 上用 svm 探测过，可行。
4. **镜像**：
   - x86 initramfs 只换 `bin/hyper-dm`。
   - arm64 的 DM 逐字节不变（0e1c8f10），镜像不用换，也不用跑 arm64 的 test-linux。
   - 旧 DM 不认 `--virtio-intx`，新 DM 不认 `--virtio-msix`，所以 gate 的修改和换镜像必须一起合入。
5. **门禁**：test-x86-dm 和 test-x86-linux，在 svm 和 vmx 上都要跑。
   - 在 guest 里切到 INTx 和 EOI-induced 退出，都还没在 vmx 上验证过，要靠 gate 覆盖。

**已知缺口**
- rng、input、i2c 和 gpio 在 MSI-X 下没有 gate 覆盖，只有 host 测试，和现在一样。
- `msi_bus` 切换依赖 guest 内核的行为，只在 6.12 上验证过。

## RED 修正（test 8a6f37b6）

- **run_x86_dm_test**：
  - DM 和 DM_VHOST 都去掉了 `--virtio-msix`。
  - vhost VM2 在 reboot 之后的 MSI-X 检查做完，再在 guest 里切到 INTx：00:03.0 和 00:04.0 先解绑，写 `msi_bus` 0，再重新绑定。然后断言：
    - IO-APIC 行正好是 {(19, virtio2), (16, virtio3)}；
    - virtio0 和 virtio1 仍然走 MSI-X；
    - ping 3/3，vsock 在 5003 端口 echo 64 KiB；
    - 两条 IO-APIC 行的计数都在增长。
  - `eventfds_check(intx=...)`：INTx 分支要求 `0 < inj <= irqfd`，MSI-X 分支要求两者都是 0。
- **run_x86_linux_test**：DM#1 和 DM#2 都加了 `--virtio-intx`，断言没有改。
- **host 测试**：不用改，`use_msix` 的静态默认值保持 0。
- **develop 上的失败**：
  - svm 的 test-x86-dm rc=2，在 `iomem_ok` 处失败：没有 MSI-X，就没有 BAR1。
  - develop 的 DM 不认 `--virtio-intx`，返回 usage，rc=2。
- **原型**：
  - x86 DM 是 82fa8a32，arm64 的 DM 仍然是 0e1c8f10，逐字节不变；
  - host-test 全部通过；
  - 候选 x86 initramfs 是 e1ff580d；
  - D 上 svm 和 vmx 的 test-x86-dm、test-x86-linux 都通过：切到 INTx 后 GSI 19 和 16 的计数都是 0 → 4，vmx 上出现了 EOI-induced 退出（0x2d）。

## 结果

- **提交**（基于 develop `38723845`）：
  - **feat `879b4e6e`**：`devicemodel/core/main.c`（+8/−8）和 `devicemodel/include/virtio_pci.h`（+2/−2）。
    - 新增 `--virtio-intx`，只在 x86 上有：用法字符串里的宏是 `VIRTIO_INTX_USAGE`，在 `GUEST_VIRTIO_BASE` 下为空。
    - 调用改成 `virtio_pci_use_msix(!vintx)`。
    - 没有 `--kernel` 时仍然拒绝。
    - `--virtio-msix` 删掉了。
    - `virtio_pci.h` 里的注释改成 "on unless the DM's --virtio-intx"。
  - **DM 二进制**：x86 从 `3aac544f` 变为 `82fa8a32`；arm64 不变，仍是 `0e1c8f10`（`red/dm-shas.txt`、`gate/feat-alone.log`）。
  - **test `39730712`**：
    - `tests/run_x86_dm_test.py`（+58/−14）：默认走 MSI-X，并加上在 guest 里切到 INTx 的那一段；
    - `tests/run_x86_linux_test.py`（+6/−4）：DM#1 和 DM#2 都加 `--virtio-intx`；
    - `tests/x86-linux-gate.sha256`：initramfs `1f7e3896` → `e1ff580d`。
    - 本机 `hv-artifacts/x86-linux-gate/initramfs.cpio.gz` 是 `e1ff580d`；备份 `archive/linux-gate-backup/x86-initramfs.cpio.gz.pre-xmsixd` 是 `1f7e3896`。D 上的备份没有核对。
  - **测试提交的演变**：
    - `8a6f37b6`：RED，在 develop 上；
    - `a217825d`：改基到 `879b4e6e`；
    - `39730712`：加上 pin。和 `a217825d` 只差 `x86-linux-gate.sha256` 那一行。
- **RED**（`rk3588-gates/xmsixd/red/`）：
  - `develop-svm-test-x86-dm.log`：rc=2，`assert iomem_ok(iomem)` 失败。
  - `develop-dm-intx.txt`：develop 的 DM（`3aac544f`）遇到 `--virtio-intx`，rc=2。
  - 候选 initramfs `e1ff580d`（`cand-SHA256SUMS`）在 svm 和 vmx 上跑 test-x86-dm，都是 `NIC INTx (GSI 19) 0 -> 4`、`socket device INTx (GSI 16) 0 -> 4`、`x86 DM PASS`。
- **审查**：PASS，有 nit，没有 Major 或 Minor。以下据协调者转述：
  - **只影响 x86**：RT、`--tee` 和 SHARE_DM 这几种模式不受影响；ivshmem 的 MSI-X 和这个开关无关。
  - **切换是可靠的**：
    - 解绑时会释放向量并清掉 MSI-X Enable；
    - `msi_bus=0` 让下一次 probe 强制用 INTx；
    - 如果 Enable 没清干净，gate 会失败。
  - **保留下来的 INTx 覆盖**：
    - linux 的 DM#1：console、blk、rng（EOI-induced 的来源）、ivshmem；
    - linux 的 DM#2：GSI 17 上的共享线；
    - DM gate 里 vhost 经切换后走 INTx。
  - 不需要 ADR。
  - **nit**：
    - N1：`--virtio-intx` 和 `--rtvm` 一起用时会被接受，但不起作用。
    - N2：命令行拒绝的那几种情况没有测试。
    - N3：本片之前就有的缺口：用户态 tap 的 NIC 走 INTx 的情况；x86 VM2 在电平线拉高时 reset 的情况。
- **门禁**（`gate/sum`，`39730712`）：

```
head 39730712 make X86=vmx test-x86-dm rc=0 time=219s [on-D-s1]
head 39730712 make test-x86-dm rc=0 time=424s [on-D-s0]
head 39730712 make X86=vmx test-x86-dm rc=0 time=216s [on-D-s1]
head 39730712 make test-x86-dm rc=0 time=428s [on-D-s0]
head 39730712 make X86=vmx test-x86-linux rc=0 time=177s [on-D-s1]
head 39730712 make test-x86-linux rc=0 time=333s [on-D-s0]
head 39730712 make X86=vmx test-x86-linux rc=0 time=172s [on-D-s1]
head 39730712 make test-x86-linux rc=0 time=328s [on-D-s0]
head 39730712 done
```

  - 8 次都是 rc=0，按 svm/vmx 成对并行（`pins.log`，32 条镜像校验全部 OK）。
  - **DM gate 的计数**（各日志的计数行）：

    | 运行 | console/disk/NIC 的 MSI-X（0/1/0 →） | vhost NIC 的 MSI-X（两次启动） | 切到 INTx 后 NIC GSI 19 / vsock GSI 16 | vsock 的 MSI-X | DM 的 irqfd 中断 |
    |---|---|---|---|---|---|
    | svm x86dm-1 | 2/64/83 | 0 → 85，0 → 47 | 0 → 4 / 0 → 4 | 16 | NIC 4，vsock 4 |
    | svm x86dm-2 | 2/66/62 | 0 → 84，0 → 47 | 0 → 4 / 0 → 5 | 14 | NIC 4，vsock 5 |
    | vmx vmxdm-1 | 2/66/83 | 0 → 80，0 → 43 | 0 → 4 / 0 → 4 | 31 | NIC 4，vsock 4 |
    | vmx vmxdm-2 | 2/67/60 | 0 → 55，0 → 39 | 0 → 4 / 0 → 4 | 22 | NIC 4，vsock 4 |

    - 切换之后每次都是 ping 3/3，vsock 64 KiB 回显通过；四次都是 `x86 DM PASS`。
    - DM 的 irqfd 计数和 guest 里 INTx 的增量一致。
    - 「HSM 注入次数等于 DM 的 irqfd 计数」在 DM gate 这边据协调者转述，计数行里没有注入次数。
  - **xlin ×4**：都是 `x86 Linux PASS`。
    - rng 走 LEVEL irqfd，HSM 注入次数等于 irqfd 计数：svm 1228/1228、1163/1163，vmx 18444/18444、17101/17101。
    - GSI 17 上 console 和 GPIO 共享那一行仍然是 `nothing unhandled`。
    - vmx 两次的 HSM trace 退出码里都有 `0x2d`，也就是 EOI-induced。
  - **二进制**（`gate/sum.local`）：svm `70b2e44c`、vmx `c7275bde`、pf `2711affc`、pfsvm `95ef7597`、arm64 `e7e4f105`、rk3588 `28e6d9ee`、hyper-trace `62183df2` / `efde220a`，和之前的门禁相同。
  - **本机检查**：
    - host-test rc=0，san=0，fail=0（`host-test.log` 98 条 PASS、0 条 FAIL）；三个 parser 自检 PASS；两个提交的 commit-msg 检查 rc=0。
    - **变异**：在 guest 里切到 INTx 的断言放宽成 `0 <= inj`，也就是一条 MSI-X 都没有 INTx 也算过（`intx=True accepts MSI-X-only: 0 injected, 0 irqfd`）。self-test rc=1，被杀（`mut-selftest.log`：`run_x86_dm_test.py:845` 的 `AssertionError`）。
    - **只有 feat**（`feat-alone.log`）：能构建，DM 是 `0e1c8f10` / `82fa8a32`；host-test rc=0；用旧测试跑 dm 的 self-test 也 PASS。
- **已知缺口**：
  - N1–N3。
  - rng、input、i2c 和 gpio 在 MSI-X 下只有 host 测试覆盖。
  - `msi_bus` 切换依赖 guest 内核的行为，只在 6.12 上验证过。

