# SETUP_SBUF 的回答带上「原来有注册」位

状态：完成（结果见文末）。Jira：HV-8（追踪与安全）。两个架构共用这段代码，ARM 优先。

## 背景

- `HC_SETUP_SBUF`（ABI 1.5）返回被替换的那次注册的 word：低 32 位是丢弃计数，再加上 `HC_SBUF_STOPPED`（bit 32）。没有旧注册时返回 0。
- HSM 的 `hsm_sbuf_add` 拿到的 prev 不为 0 时，打印「replaced a registration」。各个 gate 都断言 `REPLACED 0`，以此证明上一个模块确实注销干净了。
- **盲点**：如果旧注册没有丢弃过条目，也没有 stopped，返回的 word 就是 0，和「没有旧注册」无法区分。x86 HSM 重新加载那一片的 RED 已经证实：nounreg 变异体留下了残留注册，结果只有 trace 的 4 个 slot 报 replaced；hvlog 的 dropped 一直是 0，残留永远看不出来。ARM 也是这样。

## 设计

1. **ABI 1.15**：新增 `HC_SBUF_REGISTERED`（bit 33）。只要 slot 上原来有注册，返回的 word 就带上这一位，不管 dropped 是多少。
   - 注销（gpa 0）时同样返回带这一位的 word：HSM 打印 unregistered 时只取低 32 位和 STOPPED 位，不受影响。
   - hypercall.h 的 ABI 注释和 hypercall.c 的版本记录各加一行（1.15）。
2. **HSM 不用改**：`prev != 0` 本来就是「被替换」的判断条件，新增这一位之后条件不变，但现在能看到 dropped 为 0 的残留注册。打印的 dropped 用 `(u32)prev`，也不受影响。
   - 可选：在 `hsm_hc.h` 加上对应的 define 并写一行注释。这不改变 .ko 的行为，但 .ko 的字节可能会变，那样就要换镜像，代价不划算。所以 HSM 不动，由 GREEN 确认。
3. **调用方**：hypercall_test 和 sbuf_test 里精确比较 word 的断言要更新。`tests/svm/cases/sbuf.c`（ARM 的 make test）用的是掩码比较，由 RED 确认。
4. **不做**：
   - 改 HSM 的打印；
   - 给 replaced 再加更多信息。

## 设计模式

- 不引入新结构。只是在返回字里多加一个状态位，属于协议的扩展。

## 验证

- **RED**：在 `tests/host/sbuf_test.c` 里覆盖两种情况：
  - 注册一次，不丢弃，再注册一次，第二次的返回值必须带 REGISTERED 位。develop 上返回 0，所以失败。
  - 第一次注册，或者注销之后再注册，返回值必须是 0。
  
  同时更新现有的精确断言。另外最好在 gate 层面也有证据：nounreg 变异的 hsm.ko 在 ARM 和 x86 上应当报 REPLACED 8（develop 上是 4）。这一项只用候选镜像跑，不放进测试提交。
- **关卡②**：hypervisor 在两个架构上都变了，跑常规 8 项。

## RED 修正（2026-12-22）

- **测试提交**：RED 时是 fae3cc61；GREEN 删掉下面那个临时的 `#ifndef` 块，变成 93aa4a17；最终是 9433adb3，折入了审查的 M1。它改了 sbuf_test.c、hypercall_test.c、tests/svm/cases/hcall.c 和 tests/svm/expect/hcall.txt。
  - 测试里临时 `#ifndef HC_SBUF_REGISTERED` 定义了 bit 33，所以 develop 能编译，只是断言失败。GREEN 删掉这 3 行。
- **develop 上的失败**：
  - hypercall_test:365，版本号断言要求 1.15；
  - sbuf_test 有 8 条断言失败，其中包括「替换旧注册且旧注册没有丢弃」那条，也就是盲点本身。
- **ABI 1.15 波及的期望值**：
  - hypercall_test 的版本断言；
  - ARM make test 的 hcall case 和 expect，由 `1.14` 改为 `1.15`。
  - Linux gate 的 `ABI = "1.10"` 不受影响，因为 hsm.ko 会把版本号封顶在它自己的 minor。
  - x86 stub、hsm_test、hyper-trace 和 DM 都看不到这个 word，也不受影响。
- **门禁层面的证据**（只用候选镜像，hsm.ko 是 nounreg 变异）：
  - ARM test-linux：develop 上 REPLACED 5（有一个 hvlog slot 碰巧丢过条目），原型上 REPLACED 8。
  - x86 svm：develop 上 REPLACED 4，原型上 REPLACED 8。
  - 两个架构的残留注册现在都能全部看到。
- **HSM 不用改**：两个架构上的 hsm.ko 用源码重新编译，与 pinned 的模块逐字节相同（arm64 82810cfd，x86 3c25beee）。所以不换镜像。
- **决定：单独的 feat 提交通不过 host-test，接受这个结果。**
  - feat 改了 ABI 返回的 word 和版本号，develop 上的 hypercall_test:365（版本 1.14）和 sbuf_test 中写死旧 word 的断言，在 feat 上单独跑必然失败。
  - 这些期望值留在测试提交里更新，不挪进 feat。挪进去的话，测试提交里就只剩新增的 case，RED 先失败、再由 feat 修好这条线就不成立了。
  - 两种提交顺序都有一个提交过不了 host-test：先放 test 是 RED，先放 feat 是旧期望值。合入时两个提交一起 ff 进 develop，develop 上不会出现中间状态。

## 结果

- **提交**：
    - feat `4d05a82f`（12-22 10:56）：
        - `hypercall.h` 加 `HC_SBUF_REGISTERED`（bit 33），并更新 `HC_SETUP_SBUF` 的 ABI 注释；
        - `hypercall.c` 的 minor 升到 15，加一行 “1.15: SETUP_SBUF's HC_SBUF_REGISTERED”；
        - `sbuf.c` 在原来有注册时，把这一位或进返回的 word。
    - test：RED `fae3cc61`（10:32）→ GREEN `93aa4a17`（10:56，去掉临时的 `#ifndef`，门禁跑在这一版上）→ 最终 `9433adb3`（11:48）。最终版折入了审查的 M1：`hypercall_test.c` 钉住 `HC_SBUF_REGISTERED == 1ULL << 33`，只改了这 1 个 host 测试文件。
- **日志**：`hv-artifacts/rk3588-gates/sbufreg/`（`red/`、`gate/`）。原型、审查改动和 GREEN 产物在 `hv-artifacts/sbufreg/`（`prototype.patch`、`review.patch`、`green/`）。
- **RED**（`red/`）：
    - **develop 上的失败**（`dev-host-test.txt`、`dev-sbuf_test.txt`）：
        - `FAIL tests/host/hypercall_test.c:365: ret == 0x0001000FULL`，是版本号断言；
        - sbuf_test 有 8 条失败（第 213、259、275、288、313、325、328、400 行）。其中第 288 行就是盲点本身：替换一个没有丢弃过条目的旧注册（注释是 “replaces test_setup's”），期望 `w == HC_SBUF_REGISTERED`，develop 上返回 0。第 213 行是注销同样一个注册时的情况（“nothing dropped”）。
    - 原型（`prototype.patch`）上，`proto-host-test.txt` 里 hypercall 和 sbuf 都 PASS；`p-fix-test-qemu-hcall.log` 是 ALL PASS。
    - ABI 波及的期望值见“RED 修正”。
    - **gate 层面的证据**：候选镜像里的 hsm.ko 是 nounreg 变异。

| 运行 | develop | 原型 |
|---|---|---|
| ARM test-linux（`w-*-arm-test-linux.log`） | REPLACED 5 | REPLACED 8 |
| x86 svm test-x86-linux（`w-*-x86-test-x86-linux.log`） | `AssertionError: LOADS 1 REPLACED 4` | `AssertionError: LOADS 1 REPLACED 8` |

  - **HSM 不用改**：`green/` 里用源码重新编译的 hsm.ko 与 pinned 的模块逐字节相同（arm64 `82810cfd`、x86 `3c25beee`），所以不换镜像。
- **单独的 feat 过不了 host-test**：这是协调者的决定，理由见“RED 修正”最后一条。审查也认为可以接受：它符合 [提交约定](../../reference/commit-conventions.md) 的“提交粒度”，并且有 ENOSPC 那一片的先例（`3d15095a` / `83122746`）。审查的判断据协调者转述。
- **审查**：PASS，有几个 nit。以下据协调者转述，我只核对了 M1 的改动：
    - **ABI 兼容**：
        - `hsm_trace.c` 是唯一的使用方：注销时读 `(u32)w` 和 STOPPED，添加时判断 `prev != 0`；
        - 新旧两个 hsm.ko 都能用；
        - bit 33 原来没人用。
    - 语义正确。
    - host 层面的 6 个变异都被杀掉。
    - **M1**：这一位的值原来没有钉住，`1<<32` 的变异能存活。`9433adb3` 已修复。
    - **既有问题，不是本片引入的**：Service VM 复位时，slot 不清。
- **门禁**（`93aa4a17`，`gate/sum`）：13/13 rc=0，覆盖 8 个目标。

```
head 93aa4a17 make X86=vmx test-x86-linux rc=0 time=209s [on-D-s0]
head 93aa4a17 make test-x86-linux rc=0 time=366s [on-D-s1]
head 93aa4a17 make test-x86-linux rc=0 time=347s [on-D-s0]
head 93aa4a17 make X86=vmx test-x86-linux rc=0 time=201s [on-D-s0]
head 93aa4a17 make test-linux rc=0 time=347s [on-D-s1]
head 93aa4a17 make test-x86 rc=0 time=121s [on-D-s1]
head 93aa4a17 make test rc=0 time=838s [on-D-s0]
head 93aa4a17 make host-test rc=0 time=12s [local]
head 93aa4a17 rk3588 build rc=0 time=7s [local]
head 93aa4a17 self-tests rc=0 [local]
head 93aa4a17 make X86=vmx test-x86 rc=0 time=112s [on-D-s0]
head 93aa4a17 make test-x86-dm rc=0 time=427s [on-D-s1]
head 93aa4a17 make X86=vmx test-x86-dm rc=0 time=275s [on-D-s0]
```

  - **`make test`**：58 项 ALL PASS，其中 `HCALL: vm0 version 1.15` 和 `HCALL: vm1 version 1.15` 都通过。
  - **`test-linux`**：`Linux XVM PASS`，用真实的 hsm.ko，REPLACED 0。
  - **`test-x86`**：svm 13 项、vmx 11 项 PASS。
  - **xlin ×4**：都是 `LOADS 1 REPLACED 0`、`hcver: version rc=0 ver=0x1000f`，结果是 `x86 Linux PASS`。
  - **x86-dm ×2**：都是 `x86 DM PASS`。
  - **其余**：`host.log` 97 条 PASS、0 条 FAIL；rk3588 构建通过；两个 parser 的自检 PASS。
  - **二进制的 sha**（`stub-sha.txt`）：arm64 qemu_virt `71671fb1…`、rk3588 `25c47641…`，svm `daae1db3…`、vmx `5ffca7e9…`、pf `ffb29ca4…`。DM 和 develop 一样（arm64 `b4bfff70`、x86 `6dc20fe8`）。
  - **`9433adb3` 沿用门禁结果**：它只改了 `tests/host/hypercall_test.c`（+2/−1），门禁跑的二进制和镜像都不受影响。
- **已知缺口**：
    - RK3588 板子上的路径没有跑，只做了 rk3588 构建。
    - Service VM 复位时，slot 不清。这是既有问题。
