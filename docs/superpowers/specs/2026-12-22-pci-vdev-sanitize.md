# pci_vdev 的 host 测试在 ASan/UBSan 下运行，并补上 MSI-X 表尾的边界写

状态：完成（结果见文末）。Jira：HV-4（直通）。只改测试，不改 hypervisor 代码。ARM 和 x86 共用这段代码。

## 背景

- MSI-X qword 那一片的审查留下了 N1：把 `msix_mmio` 判断表尾的 `<` 改成 `<=`，这个变异体能活下来。
  - 这样改之后，正好落在 `tbl + 16·n` 的一次写会去同步 `v->msix[n]`，越过了数组末尾。
  - 现有的「超出 32 项」case 写的是 0x220C，没有落在边界上。
- 原因是 `pci_vdev_test` 没有开 sanitizer。开了 sanitizer 的 host 测试只有 vits、vgic_mmio 等 4 个。

## 设计

1. `pci_vdev_test` 的构建规则加上 `-fsanitize=address,undefined -fno-sanitize-recover=all`，和 vits_test 的写法一样。
   - UBSan 的 bounds 检查能确定地抓到 `v->msix[n]` 这种对定长数组的越界下标，不依赖栈上的垃圾值。
2. 在 `tests/host/pci_vdev_test.c` 里新增一个 case：对表尾 `tbl + 16·n` 做 4 字节写和 8 字节写，结果应该是不绑定、写入被丢弃。
3. **不做**：给所有 host 测试都开 sanitizer。这会扩大范围，作为后续候选另记。

## 验证

- **RED**：
  - develop 上这个测试应当是通过的，因为代码本身是对的。所以这一片的「红」体现在变异体上：`<=` 变异体在 sanitizer 下必须失败，没有 sanitizer 时应该能活下来。
  - 已有的 149 条断言在 sanitizer 下必须照样通过。如果 sanitizer 报出别的问题，记录下来交给我决定，不在本片里顺手修。
- **关卡②**：只改了测试，所以范围缩小为 host-test、self-test 和 commit-msg。hypervisor 二进制不变，QEMU 目标沿用 msixq 那次 gate 的结果。

## 结果

- **提交**：test `543019ef`（基于 develop `86fd468a`）。
  - 改了两个文件：`Makefile`（+4/−2）和 `tests/host/pci_vdev_test.c`（+10）（`gate/diffstat.txt`）。除这两处以外，树和 develop 完全一样。
  - RED 最初提交为 `171cf97a`。之后 amend 成 `543019ef`，只多了 `Makefile` 里的一处：`pt_pci_test` 也加上同样的 sanitizer 选项，因为它也编进了 `pci_vdev.c`。这比「设计」第 1 条多了一个规则。
- **新 case**：在 `test_msix_qword` 里，对 guest 可见 32 项之后的第一个地址 0x2200（即第 32 项，下标从 0 算）做三次写：一次 4 字节写，以及 0x2200 和 0x2208 上的两次 8 字节写。
  - 期望：不同步、不绑定；设备侧对应的表项保持全零；下一 dword 0x220C 保持 `0x00010001`；`msix[31].ctl` 不变；8 字节读回 `~0`。
- **RED**（`red/`）：
  - 已有断言在 sanitizer 下照样通过：`pci_vdev PASS (149 assertions)`（`dev-san-existing.txt`）。加上新 case 后是 `pci_vdev PASS (155 assertions)`（`dev-san-new.txt`）。sanitizer 没有报出别的问题。
  - `pt_pci_test` 在 sanitizer 下也干净：`pt_pci PASS (373 assertions)`（`pt_pci-san-probe.txt`）。
  - **变异体**：

    | 变异 | 日志 | 结果 |
    |---|---|---|
    | 表尾判断 `<` → `<=`（`msix_mmio`），有 sanitizer | `m-le-san.txt` | 杀：`SUMMARY: AddressSanitizer: stack-buffer-overflow hypervisor/common/pci/pci_vdev.c:530 in msix_mmio` |
    | 同上，无 sanitizer | `m-le-nosan.txt` | 杀：`FAIL tests/host/pci_vdev_test.c:592`，`pci_vdev FAIL (155 assertions)` |
    | `skip8`（8 字节写不同步） | `m-skip8-san.txt` | 杀：500 起 11 条 FAIL |
    | `wasonafter`（整个访问完成后才取 `was_on`） | `m-wasonafter-san.txt` | 杀：494、570、574 三条 FAIL |
    | `wrongidx`（同步到错误的表项） | `m-wrongidx-san.txt` | 杀：从 489 起多条 FAIL |

  - 抓到越界的是 **ASan** 报的 stack-buffer-overflow，不是「设计」第 1 条预期的 UBSan bounds 检查。
  - 无 sanitizer 时 `<=` 变异也失败了。这和「验证」里「应该能活下来」的预期不同：越界读到的值恰好让 592 行的断言失败。据协调者转述，这只是栈布局造成的，不可靠。
  - 后三个 qword 变异体的定义见 msixq spec，它们在那一片已经被杀过，这里是在 sanitizer 构建下重新确认。
- **审查**：PASS，没有 finding。以下据协调者转述：
  - `<=` 变异在 5 次运行中 5 次失败；
  - 另有 3 个边界变异被杀；
  - 0x2200 确认是隐藏的第 32 项；
  - CI 上有 libasan；
  - 这一片关掉了 msixq 的 N1。
- **门禁**（缩小范围，`rk3588-gates/vdevsan/gate/sum`）：

```
make host-test (clean build/host) rc=0 time=43s
self-tests rc=0
check-commit-message rc=0
```

  - **`host.log`**：0 条 FAIL。PASS 行和 msixq 门禁的 `host.log` 逐行比较，只有一处不同：`pci_vdev PASS (149 assertions)` → `pci_vdev PASS (155 assertions)`。`pt_pci PASS (373 assertions)` 不变。
  - **二进制的 sha**（`stub-sha.txt`）：arm64 qemu_virt `e7e4f105…`、svm `a77bc84a…`、vmx `4325a15d…`、pf `b90ae8cb…`，和 msixq 门禁相同。所以 QEMU 目标沿用 msixq 门禁（`60921fbb`，13/13 rc=0）的结果。
  - **独立变异检查**（`gate/mutant.log`）：
    - 528 行的 `<=` 变异：用新测试文件时 rc=1（ASan，`pci_vdev.c:530`）；换回 develop 的测试文件、同样开 sanitizer 时 rc=0，`pci_vdev PASS (149 assertions)`，也就是存活。新 case 正是杀它的那一条。
    - 487 行 `msix_dword` 里的 `<=` 变异：两种测试文件下都 rc=1（ASan，`pci_vdev.c:492`）。说明只要开了 sanitizer，已有的 case 就能杀它。
    - 对照（不变异，同一个 scratch 构建）：`pci_vdev PASS (155 assertions)`，rc=0。
  - **其余**：两个 parser 自检 PASS；`commitmsg.log` rc=0。
- **已知缺口**：
  - ~~其余 host 测试仍然不开 sanitizer（「设计」不做的那条）。~~
  - ~~`pt_pci_root_test` 同样编进了 `pci_vdev.c`，但它的构建规则没有加 sanitizer 选项。~~
  - 2026-12-22 补：以上两条已关闭，现在所有 host 测试都在 ASan/UBSan 下构建（[spec](2026-12-22-host-test-sanitize.md)）。
  - 没有在 RK3588 板子上跑；本片不改 hypervisor 代码。

