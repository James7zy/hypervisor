# test-linux 的 VM1 外部中止步骤：消除控制台竞态

日期：2026-12-25　状态：完成（`05229f25`）　Jira：HV-292

## 问题

`tests/integration/run_linux_xvm_test.py` 让 VM1 读一个没有 DM 应答的地址，确认内核收到同步外部中止。
后台 `insmod` 触发 oops 的同时，脚本已在同一控制台输入下一条命令。命令回显会插进 oops 行，
`assert sea_only(sea1)` 随之失败。D 负载高时多次出现，与 hypervisor 无关。

## 范围

1. 该步骤（及 VM0 上同样的步骤，如果有同样的竞态）在 oops 输出期间不向控制台输入。
2. 检查强度不降：仍要求恰好是预期的 oops，段内不得有其它 panic / Internal error / `[hv] BUG`。
3. 自检里留一个能复现该交错的用例。

不做：hypervisor 改动、其它步骤的重构、host test 的忙等问题（另行处理）。

## 同一切片的真机项

RK3588 补跑直通 SPI 改路由压力测试（上一切片的缺口），hypervisor 为 develop 6895ff20。

## 最终做法

依据 `rk3588-gates/abortrace/red/scope.md`、`green/` 和 `gate/sum`。实现：`05229f25`，只改 `tests/integration/run_linux_xvm_test.py`
（+97 −14），hypervisor、场景、Makefile 和镜像都不变。下文行号指 develop `6895ff20` 的这个文件。

### 原因

步骤分两条命令：命令 A 在后台启动 `insmod` 后立即返回，`command()` 匹配到 A 的 END 行就输入命令 B（轮询 `/tmp/sea.rc`）。
B 的回显和 insmod 的 oops 同时写在同一个控制台上，回显字符插进 oops 行，`sea_only` 看到的 `Internal error:` 不以 `SEA_OOPS` 开头，
于是失败。`sea_only` 的判断本身是对的。证据：`ptspi/gate/lin-1-transcript.log` 8337–8376 行（`...%s_BEGINInternal error:
synchronous extern\al abort ...`，之后行首依次多出 B 命令的回显字符），以及 ptspi GREEN 临时 runner 那次失败的同样模式。

三处这样写：VM2（实时 VM，:1816–1825）、VM1（:2860–2870）用 `sea_only` 检查，会误报；VM0 的最后一步（:3033–3044）只查 dmesg，
不会失败，只是控制台乱。三处一起改。别的步骤都不预期 oops。

### 改法

新的 `abort_rc(q, insmod)` 替换三处「后台启动 + 轮询」，调用处的 `mark`、`sea_only`、dmesg 检查、vCPU1 仍在运行的检查不变：

- **一条命令**：后台启动 insmod、轮询 `/tmp/sea.rc` 最多 10 s、`printf 'SEA_RC=%s\n'` 打出它的内容，写在同一行。shell 读完整行才执行，
  insmod 运行时控制台上已经没有输入。
- **带标记的状态**：oops 可能落在这条命令的回复里，所以按 `SEA_RC=` 找退出码，不取回复的最后一个词（RED 原型取最后一个词，
  合入前改成了标记）。返回 `"139"` 等字符串；没结束返回 `""`，找不到标记返回 `None`。调用处断言 `rc == "139"`。
- **等 oops 结束**：退出码是 139 时，从这一步开始的位置在 transcript 里找 `^---\[ end trace [0-9a-f]+ \]---$`（`SEA_END`，按整行匹配），
  没找到就 `q.read(0.2)` 继续读，最多 10 s，超时报 `insmod killed, but no oops end on the console`。被 hypervisor 行切断的
  end trace 行由 `print.c` 整行重写，所以等得到完整的一行。
- **没有 abort 时**：轮询 10 s 后状态为空，不等 end trace，由调用处原来的断言报出，失败消息不变。
- `sea_only` 和 `PANIC` 都没改。

### 自检（`--self-test`）

- 从 lin-1 摘的真实控制台：`sea_only` 拒绝它；去掉那一处回显就通过。问题只在回显，检查强度不变。
- 确定性的伪控制台 `FakeConsole`：oops 被下一条输入打断时每 40 字节插一个回显字节。旧的两条命令写法在它上面 `sea_only` 失败；
  `abort_rc` 在三种情况下都返回 `"139"` 且 `sea_only` 通过：oops 整段在回复里、oops 尾部在状态之后、end trace 要再读一次才来
  并且被一条 hypervisor 行切断。没有 abort 时返回 `""`；oops 没有 end trace 时报 `no oops end`。

没有单独的 RED 提交：竞态在输入时序里。真实控制台的用例在 develop 上也通过（`sea_only` 拒绝被打断的 oops 本来就对）；伪控制台的
用例要调用 `abort_rc`，在 develop 上只会因为 NameError 失败。所以测试和修复在同一个提交里。

### 门禁

| 项目 | 平台 | 结果 |
|---|---|---|
| GREEN：`make test-linux` × 6，同时另一个 slot 循环跑 `make test` | QEMU（D） | 5 次 `Linux XVM PASS`；1 次（第 2 次）rc=2，失败在另一个步骤：:2065 的 USB 检查，一行内核消息（`hrtimer: interrupt took 19307712 ns`）落进了命令的回复。中止步骤共跑了 16 次（5 次通过的各 3 次，失败那次在 VM2 的 1 次），全部通过 |
| GREEN：压着跑的 `make test` | QEMU（D） | 3 次 rc=0，每次 58 行 `ALL PASS` |
| 独立验收：`make test-linux` × 3，同时另一个 slot 循环跑 `make test` | QEMU（D），`05229f25` | 3 次 `Linux XVM PASS`；没有内核行落进命令回复（0 行 hrtimer） |
| 独立验收：中止步骤（`gate/abort_steps.py`） | 上面 3 次的 transcript | 9 次都是一条命令、`SEA_RC=139`、end trace 在回复里；从 insmod 启动到 end trace 之间没有输入任何字符（VM2 / VM1 / VM0 各约 1.7 / 1.8 / 1.9 KB） |
| 对照：旧写法（ptspi `64c882c1` 的 3 份 transcript） | 同一脚本 | VM2 那一步都没被打断（end trace 在轮询命令之前）；VM1 那一步 3 次都被输入了轮询命令的 `printf '\n%s_BEGIN`，包括通过的 2 次；VM0 那一步在跑到的 2 次里都被输入了（失败那次没跑到 VM0） |
| 独立验收：`make test` × 2（压着 test-linux） | QEMU（D） | rc=0，每次 58 行 `ALL PASS`，与基线相同 |
| 本机：5 个 runner 的 `--self-test`、静态检查、check-arch-boundary、check-offsets | 本机 | 都 rc=0；`run_linux_xvm_test` 输出 `parser self-test PASS`，含新的中止用例 |

板上的直通 SPI storm 在同一切片里补跑（hypervisor 为 develop `6895ff20`），结果和限度记在
[直通 SPI 改路由报告](../../reports/2026-12-24-arm-pt-spi-reroute.md)的「2026-12-25 补：板上的 storm」。本片的改动只在 runner，
不需要再上板。

### 已知缺口

- **内核消息落进命令的回复**：任何一步都可能被打到，GREEN 的第 2 次就是（:2065，`hrtimer: interrupt took …`）。本片只处理了
  中止步骤里自己输入造成的交错。
  2026-12-28 补：`hrtimer: interrupt took N ns` 这一行（独占一行，或只跟在 shell 提示符后面）由 `Qemu.wait` 统一去掉，
  transcript 和日志照留；其他内核消息、以及插在别的文字中间的，仍会被打到。依据是 runner 自检；合入时的门禁里没有出现过这一行。
- **`abort_rc` 自己的两道防护没有自检覆盖**：从这一步的位置开始找 end trace，以及按整行匹配、不认被切断的半行。去掉任何一道，
  后果只会是误报失败，不会让错误通过。
- **`abort_rc` 不先删 `/tmp/sea.rc`**：同一个 VM 里上一次留下的文件会被当成这次的状态。
- **VM0 的最后一步没有 `sea_only` 检查**，只查 dmesg 里有预期的 oops。
