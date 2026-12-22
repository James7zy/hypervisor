# 直通 MSI-X 表的 8 字节写只绑定一次

状态：完成（结果见文末）。Jira：HV-4（直通）。代码在 `hypervisor/common/pci/pci_vdev.c`，ARM 和 x86 共用。

## 背景

- `msix_mmio` 把一次 8 字节访问拆成两个 dword，依次交给 `msix_dword`。
- `msix_dword` 每写一个 dword 就调用一次 `msix_sync`。表项处于未屏蔽状态时，`msix_sync` 会用当前的影子副本调 `ptdev_msi_set` 重新绑定，然后改写设备的表项。
- 所以对一个未屏蔽的表项做 8 字节写，比如一次写完 Address 的低、高两半，或者一次写 Data 和 Vector Control，会绑定两次。第一次用的是只更新了一半的消息：新的低半配旧的高半，或者新 Data 配旧的 ctl。
- 这个半新半旧的消息会被拿去绑定：
  - 它可能指向错误的目标，设备在两次绑定之间有可能按它投递一次中断；
  - 它也可能被拒绝（rc < 0），设备向量就会被屏蔽一下，再在第二次绑定时打开。
- 架构文档里记过这个已知缺口：「不屏蔽直接改写 MSI-X 表项、64 位的表写入也没有覆盖」。
- Linux 改写前总是先屏蔽，所以现有的 gate 看不到这个问题。

## 设计（候选，RED 确认）

1. 一次访问只同步一次：`msix_dword` 只更新影子副本，返回所在表项的序号；`msix_mmio` 在两个 dword 都处理完之后，对这个表项调用一次 `msix_sync`。
   - 对齐的 8 字节访问不会跨越 16 字节的表项，所以同步一次就够。
   - `was_on` 取访问之前的状态。
2. 4 字节的未屏蔽改写仍然每个 dword 绑定一次。PCI 规范规定，表项未屏蔽时改写 Address 或 Data，结果由实现决定。这和 ACRN 的做法一致，由 RED 对照 `../acrn-hypervisor` 的 vmsix 确认。
3. **不做**：
   - 在 4 字节改写之间延迟绑定；
   - 改 PBA。

## 设计模式

不引入新结构，只是把同步从每个 dword 挪到每次访问。

## 验证

- **RED**：在 `tests/host/pci_vdev_test.c` 里覆盖：
  - 对未屏蔽的表项，用一次 8 字节写同时改 Address 的低、高两半：只调用一次 `ptdev_msi_set`，并且参数是完整的新消息。develop 上会调两次，第一次是半新的消息。
  - 用一次 8 字节写同时改 Data 和 ctl（取消屏蔽）：绑定一次，用的是新 Data。
  - 屏蔽状态下的 8 字节写：不绑定。
  - 4 字节写的行为保持不变。
- **关卡②**：hypervisor 在两个架构上都变了，跑常规 8 项。x86 dm 用 e1000e 的 MSI-X，ARM test-linux 有直通设备，都能覆盖到。

## RED 修正（2026-12-22）

- **测试提交**：RED 时是 6dab6d23，之后原样 cherry-pick 为 60921fbb（放在 feat 之上），改的是 `tests/host/pci_vdev_test.c`。fake 的 `ptdev_msi_set` 会记下前 4 次调用的 addr 和 data。新增的 `test_msix_qword` 共 6 个 case。
- **develop 上失败的 3 个 case**（558、565、570）：
  - 用一次 8 字节写改 Address：绑定了两次，第一次用的是「新低半 + 旧高半」。
  - 用一次 8 字节写同时改 Data 和 ctl：绑定了两次。
  - 用一次 8 字节写屏蔽表项：先用新的 Data 绑定了一次。
- **ACRN 的做法**（vmsix.c `rw_vmsix_table`，pci_pt.c `pt_vmsix_handle_table_mmio_access`）：
  - 4 字节和 8 字节的写都整体 memcpy 进虚拟表项，每次访问只调一次 `remap_one_vmsix_entry`。
  - 表项未屏蔽时，改写 addr 或 data 也会重新映射。
  - 这和候选修法、以及我们 4 字节写的行为一致。
  - 两处细节和我们不同，本片都不处理：
    - ACRN 每次重新映射前都会先屏蔽物理向量；
    - 表项已经屏蔽时，ACRN 每次写都会再屏蔽一次。
- **原型**：hv-artifacts/msixq/prototype.patch，只改 pci_vdev.c，host-test 全部通过。
- **变异体全部被杀掉**：
  - 每个 dword 同步一次；
  - 在整个访问完成之后才取 was_on；
  - 8 字节写不同步；
  - 同步到错误的表项。
  
  「在第一个 dword 之后取 was_on」对 8 字节写和修法是等价的：对齐的 8 字节写的第一个 dword 是 addr 的低半或 data，不会改 ctl。所以只有现有的 4 字节 case 能杀掉它。
- **QEMU**：拿不到证据。Linux 用 32 位 writel 逐个写表项，而且改写前会先屏蔽，所以没有 gate 会对一个未屏蔽的表项做 8 字节写。证据只有 host 层面的。

## 结果

- **提交**：
    - fix `5e494b74`（12-22 11:58，`[kernel][fix]`），只改 `hypervisor/common/pci/pci_vdev.c`：
        - `msix_dword` 只更新影子副本，不再调用 `msix_sync`；
        - `msix_mmio` 在 `vdev_lock` 下、`decodes()` 之后，取出访问前的 `was_on` 和所在表项，所有 dword 写完后只调一次 `msix_sync`。
    - test `60921fbb`（11:58），改动与 RED 的 `6dab6d23` 相同（diff 逐字一致），只改 `tests/host/pci_vdev_test.c`。
- **日志**：`hv-artifacts/rk3588-gates/msixq/`（`red/`、`gate/`）。原型在 `hv-artifacts/msixq/prototype.patch`。
- **RED**（`red/`）：
    - **develop 上的失败**（`dev-pci_vdev_test.txt`）：

      ```
      FAIL tests/host/pci_vdev_test.c:558: set_n == 1U && set_idx == 2U && set_addrs[0] == 0x2FEE03000ULL && set_datas[0] == 0x41U
      FAIL tests/host/pci_vdev_test.c:565: set_n == 1U && set_idx == 2U && set_addrs[0] == 0x2FEE03000ULL && set_datas[0] == 0x77U && (bar32(0x202C) & 1U) == 0U
      FAIL tests/host/pci_vdev_test.c:570: set_n == 0U && bar32(0x202C) == 0x00010001U
      ```

    - 和 ACRN 的对比见“RED 修正”：每次访问重新映射一次，和本片的做法一样。
    - 原型的 host-test 全部通过（`proto-host-test.txt`）。
    - **变异**：

| 变异 | 失败的行 |
|---|---|
| `skip8`（8 字节写不同步） | 500、501、504、508、521 …（现有 case 也被杀） |
| `wasonafter`（整个访问完成后才取 `was_on`） | 494、570、574 |
| `wasonfirst`（第一个 dword 之后取 `was_on`） | 只有 494，即现有的 4 字节 case；对 8 字节写它和修法等价 |
| `wrongidx`（同步到错误的表项） | 489、490、491、494、500 … |

  - “每个 dword 同步一次”就是 develop 本身，被上面 558、565、570 三条杀掉。
  - **QEMU 上拿不到证据**：Linux 用 32 位写，并且改写前先屏蔽。
- **审查**：PASS，有几个 nit，没有 Major 或 Minor 级别的问题。以下据协调者转述：
    - **和 ACRN 的差别不算缺陷**：
        - 只有新绑定（rc 1）时才写物理的 addr 和 data，那时向量是屏蔽的；
        - 重新绑定只改 IRTE 或 ITS，不碰设备里的消息，所以不会出现半新半旧的有效消息。
    - **审查方的变异**：5 个被杀；`was_on = ent` 存活，判断为等价变异。
    - **N1**：表尾边界从 `<` 改成 `<=` 的变异存活。它会越界读 `msix[n]`，但边界 case 只有在 sanitizer 下才能抓到，所以记为已知缺口。
- **门禁**（`60921fbb`，`gate/sum`）：13/13 rc=0，覆盖 8 个目标。

```
head 60921fbb make X86=vmx test-x86-linux rc=0 time=216s [on-D-s0]
head 60921fbb make test-x86-linux rc=0 time=353s [on-D-s1]
head 60921fbb make test-x86-linux rc=0 time=345s [on-D-s0]
head 60921fbb make X86=vmx test-x86-linux rc=0 time=186s [on-D-s0]
head 60921fbb make test-linux rc=0 time=340s [on-D-s1]
head 60921fbb make test-x86 rc=0 time=120s [on-D-s1]
head 60921fbb make test rc=0 time=837s [on-D-s0]
head 60921fbb make host-test rc=0 time=11s [local]
head 60921fbb rk3588 build rc=0 time=5s [local]
head 60921fbb self-tests rc=0 [local]
head 60921fbb make X86=vmx test-x86 rc=0 time=112s [on-D-s0]
head 60921fbb make test-x86-dm rc=0 time=422s [on-D-s1]
head 60921fbb make X86=vmx test-x86-dm rc=0 time=400s [on-D-s0]
```

  - 下面说的 “diff 为空”，是和上一片（sbufreg）门禁的同名运行比，数字归一化、去掉构建输出之后。
  - **`make test`**：58 项 ALL PASS。
  - **`test-linux`**：`Linux XVM PASS`，diff 为空。覆盖到的 MSI-X 包括 ivshmem-msix 经 ITS（`ivshmem-msix on ITS-PCI-MSIX-0000:00:01.0 … 8 doorbells -> 8 LPIs`），以及 Service VM 的 `xhci_hcd at 00:0d.0 on 1 MSI-X vectors`。
  - **`test-x86`**：svm 13 项、vmx 11 项 PASS，diff 为空。
  - **xlin ×4**：都是 `x86 Linux PASS`，diff 为空。
  - **x86-dm ×2**：都是 `x86 DM PASS`，diff 为空。覆盖到 edu 的 MSI 迁移、e1000e 的 MSI-X（5 个向量，以及向量 1 和 3 的迁移）、igbvf 的 SR-IOV MSI-X、vsock 的 INTx 计数。
  - **其余**：`host.log` 97 条 PASS、0 条 FAIL（`pci_vdev PASS (149 assertions)`）；rk3588 构建通过；两个 parser 的自检 PASS；`commitmsg.log` rc=0。
  - **二进制的 sha**（`stub-sha.txt`）：arm64 qemu_virt `e7e4f105…`、rk3588 `28e6d9ee…`，svm `a77bc84a…`、vmx `4325a15d…`、pf `b90ae8cb…`。DM 不变（arm64 `b4bfff70`、x86 `6dc20fe8`）。
- **已知缺口**：
    - ~~N1：表尾边界的越界读，只有在 sanitizer 下才能测出来。~~
      - 2026-12-22 补：已关闭。`pci_vdev_test` 改在 ASan/UBSan 下运行，并补上了表尾写的 case，`<=` 变异会被杀（[spec](2026-12-22-pci-vdev-sanitize.md)）。
    - QEMU 上做不出对未屏蔽表项的 8 字节写，证据只有 host 测试。
    - 没有在 RK3588 板子上跑。
