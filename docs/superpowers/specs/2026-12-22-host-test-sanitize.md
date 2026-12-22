# host-test 全部在 ASan/UBSan 下构建（限时，只收干净的测试）

状态：完成（结果见文末）。Jira：HV-8（追踪与安全，含测试基础设施）。共用代码，对 ARM 和 x86 都有好处。

## 背景

- 目前只有 6 个 host 测试开了 `-fsanitize=address,undefined -fno-sanitize-recover=all`：vits、vgic_mmio 等，加上上一片加的 pci_vdev 和 pt_pci。
- 上一片的 N1 说明：没开 sanitizer 时，越界读能悄悄通过。其余 90 多个 host 测试也编译了大量 hypervisor 的共用代码（vgic、sbuf、hypercall、virtio、pci、x86 的指令解码等），同类问题可能还藏在里面。

## 设计

1. **统一加 sanitizer**：在 Makefile 里加一个 `HOST_SAN := -fsanitize=address,undefined -fno-sanitize-recover=all`，让所有 host 测试的构建规则都带上它。
   - 已经单独写了这些 flag 的 6 条规则，改为引用 HOST_SAN。
2. **只收干净的**：开了之后，凡是 sanitizer 报错的测试，先把它的规则排除在外（列在一个变量里，并注释原因）。
   - 每一个报错都要记录：文件、行号、报错类型、初步判断是测试的 fake 有问题，还是被测的 hypervisor 代码有问题。
   - 修复另开后续切片，本片不修（范围锁）。
3. **限时**：RED 加 GREEN 一共一个工作轮次。到时间还没理清的测试，一律排除并记为已知缺口。

## 设计模式

- 不引入新结构。用一个 Makefile 变量收拢重复的 flag，和仓库里已有的 `HOST_TEST_CFLAGS` 是同样的写法。

## 验证

- **RED**：本片的「红」就是 sanitizer 的报错清单。先把每个报错都列出来，再决定排除哪些测试。
- **关卡②**：只改了 Makefile。跑 host-test，检查不影响其他 target，确认 hypervisor 二进制没变，QEMU 结果沿用；再跑 self-test。
- **CI**：GitHub CI 会跑 `make host-test`，它已经在编译带 sanitizer 的测试，所以不需要改 CI。

## RED 调查结果与决定（2026-12-22）

- **调查**：98 个 host 测试在 ASan/UBSan 下全部能编译，95 个运行干净。报错的 3 个都是测试自身的问题，hypervisor、devicemodel 和 guest 的代码都没有发现问题。
  - **insn_decode_test**：UBSan 报 `int` 左移 30 位溢出，出在测试里的 `enc_pair` / `enc_single` 宏（第 17–23 行），被测的解码器不涉及。
  - **ivshmem_test 和 xhci_test**：LSan 报泄漏。原因是 DM 没有设备 deinit，设备状态本来就是活到 DM 进程退出的；测试把栈上那个唯一持有指针的 `pci_vdev` 丢掉了。
- **开销**：测试运行时间从 5.78 秒增加到 7.46 秒（1.3 倍），构建时间从 35 秒增加到 68 秒（1.9 倍）。
- `HOST_TEST_CFLAGS` 覆盖所有 host 测试的规则。dm-x86 和 hyper-trace-x86 是静态链接的，不用 `HOST_TEST_CFLAGS`，也不受影响。check_offsets 也不受影响。
- **决定：一个不排除，也不关 LSan，三处都在测试里修。**
  1. 在 `HOST_TEST_CFLAGS` 后面追加 `$(HOST_SAN)`。原来 6 条单独写了这些 flag 的规则，去掉重复的部分。
  2. insn_decode_test 的宏在移位之前先把操作数转成 u32。
  3. ~~ivshmem_test 和 xhci_test 改成让 `pci_vdev` 一直可达，比如改为 static 或全局变量。~~这和 DM 里设备的生命周期一致，所以不需要加 deinit，也不需要 suppression。
     - **更正（2026-12-22）**：让 `pci_vdev` 保持可达没有用，因为 `init_pci` 在两个 case 之间会释放 vdev。泄漏的其实是 `vdev->arg` 指向的设备状态。
       - 改法：每个测试在文件作用域放一张 `static void *volatile state[PCI_SLOTMAX + 1]`，由 `add()` 在 `pci_emul_add` 成功后填入 `(*d)->arg`。
       - 用 `volatile`，是为了不让编译器把这些存储优化掉。
       - 放在文件作用域，是因为 `-Werror=unused-but-set-variable`（据协调者转述）。
- 这一片只改测试和 Makefile，hypervisor 的二进制不变。

## 结果

- **提交**：test `bddf83c9`（基于 develop `94825689`）。改了 4 个文件，+49/−23（`gate/diffstat.txt`）：`Makefile`、`tests/host/insn_decode_test.c`、`ivshmem_test.c`、`xhci_test.c`。
  - **Makefile**：
    - 新增 `HOST_SAN := -fsanitize=address,undefined -fno-sanitize-recover=all`，追加在 `HOST_TEST_CFLAGS` 的末尾，并注释了原因；
    - 去掉了原来 6 条规则（pci_vdev、pt_pci、vits、vgic_mmio、vpsci、vgic_sgi）里各自重复写的这些 flag。
  - **insn_decode_test**：`enc_pair` / `enc_single` 在左移 30 位之前先转成 `(u32)`。
  - **ivshmem_test 和 xhci_test**：各加一张 `state[]` 表和一个 `add()` 辅助函数，原来直接调用 `pci_emul_add` 的地方都改成走 `add()`。
  - **断言数不变**（`gate/host.log`）：`insn_decode PASS (343 assertions)`、`ivshmem PASS (64 assertions)`、`xhci PASS (1193 assertions)`。
- **RED 调查**（`rk3588-gates/hsan/red/findings.md`）：
  - **构建**：`host-test` 的全部 103 个前置目标（二进制和 dtb）都分两次构建：一次照现有 flag，一次加 sanitizer。两次都能编过，没有 -Werror 方面的问题。
  - **运行**：98 条测试命令，用两次构建的产物各跑一遍。
    - `run-base/summary.tsv`：98 行，全部 rc=0。
    - `run-san/summary.tsv`：98 行，有 3 行 rc≠0：`insn_decode_test`、`ivshmem_test`、`xhci_test`。其余 95 个干净。
  - **3 个报错**都在测试这一侧：
    - insn_decode：UBSan shift-out-of-bounds，在 `insn_decode_test.c:146`。
    - ivshmem：LSan 报 128 B / 2 个对象，分配点 `ivshmem.c:210 ivshmem_init`。
    - xhci：LSan 报 1103168 B / 1 个对象，分配点 `xhci.c:1026 xhci_init`。
  - **开销**：运行总时间 5.78 s → 7.46 s（两个 `summary.tsv` 的第 3 列求和，我重新算过），构建 35 s → 68 s。
- **审查**：PASS，有 nit。以下据协调者转述：
  - Makefile 里 `HOST_SAN` 的定义顺序和作用范围都对；CI 的其他 job 不受影响。
  - `build/host` 下 106 个可执行文件都带 `__asan_init`。
  - DM 没有 deinit 或热拔出的路径，真实的 `init_pci` 只在启动时跑一次，所以这两张表不会掩盖真实的泄漏。
  - 解码器本身已经用的是无符号移位。
  - **N1（不并入）**：两张表按 slot 编号索引。如果将来某个 case 在两次 `init_pci` 之间重用同一个 slot，前一个状态就会被覆盖，LSan 会报出一个假泄漏。
    - 不并入的理由：现在没有 case 重用 slot；而且就算出问题，也是大声报错，不会悄悄漏过。
- **门禁**（`rk3588-gates/hsan/gate/sum`）：

```
make host-test (clean build/host) rc=0 time=77s
self-tests rc=0
check-commit-message rc=0
```

  - **`host.log`**：
    - 0 条 FAIL，0 处 `Sanitizer` 或 `runtime error`。
    - 和 xvgd 门禁 `host.log` 的 PASS 行逐行比较，完全相同。`grep -c PASS` 两边都是 98。
    - 98 条编译命令里有 96 条带 `-fsanitize`，不带的 2 条是静态链接的 `cc -static …`，即 dm-x86 和 hyper-trace-x86。
    - `pt_pci_root_test` 的编译命令现在也带上了 sanitizer。
  - **diff 范围**：只有 `Makefile` 和 `tests/host/`。
  - **二进制的 sha**（`gate/stub-sha.txt`）：这 10 个都和 xvgd 门禁相同：svm `70b2e44c…`、vmx `c7275bde…`、pf `2711affc…`、pfsvm `95ef7597…`、arm64 qemu_virt `e7e4f105…`、rk3588 `28e6d9ee…`、DM（arm64 `b4bfff70`、x86 `6dc20fe8`）、hyper-trace `62183df2…` 和 hyper-trace-x86 `efde220a…`（hyper-trace 这两个是和 develop 比的）。所以所有 QEMU 目标沿用 xvgd 的 `gate/` 和 `gate2/`。
  - **泄漏变异**（`gate/leak-mutant.log`）：
    - 把 ivshmem `add()` 里的 `state[slot] = (*d)->arg;` 换成 `(void)0`：rc=1，`SUMMARY: AddressSanitizer: 128 byte(s) leaked in 2 allocation(s).`，分配点 `ivshmem_init devicemodel/hw/ivshmem.c:210`。
    - 对照（存储保留）：rc=0，`ivshmem PASS (64 assertions)`。
  - **CI**：`.github/workflows/ci.yml` 里只有 ARM64 这个 job（`runs-on: ubuntu-24.04`）跑 `make host-test`；svm 和 vmx 两个 job 跑的是 `test-x86`。「develop 的 CI 已经编过带 sanitizer 的 host 测试」据协调者转述，我没有查 CI 记录。
  - **其余**：两个 parser 的自检 PASS；`commitmsg.log` rc=0。
- **已知缺口**：
  - N1：表按 slot 编号索引，重用 slot 会报假泄漏。
  - 静态链接的 dm-x86 和 hyper-trace-x86 不能用 ASan。
  - xhci 的泄漏变异没有跑。
  - 没试 clang、`-O0`，也没试其他 sanitizer（比如给 -pthread 的测试用 TSan）（findings.md 的「Not covered」）。

