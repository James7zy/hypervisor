# ARM：待决 SGI 改由目标 vCPU 自己的锁保护

- 状态：**关卡①通过**，已实现，真机达到全部门限，评审 PASS，合入门禁全部通过（D 上 56 项、RK3588 两台 Linux VM，均一次通过），见第 10 节；L2、L4 的判法上板前改过（第 4 节）。日期 2026-12-30
- 基线：develop `10b07f23`。`A/` = `hypervisor/arch/arm64/`
- 来源：[kick-storm](2026-12-29-kick-storm.md) 缺口 G4
- 风险：R2（所有 VM 的中断投递都走这里）
- 证据：`hv-artifacts/rk3588-gates/sgilock/arch/`（原型 `cand.diff`，脚本 `t.py`、`t2.py`、`runb.sh`，结果 `runb2.out`）；真机旧数据在 `fairlock/arch/board/run1.log`

证据等级：**B** = RK3588 上测到；**H** = 产品源码在 host 上跑过；**R** = 读源码或反汇编；**I** = 推断。

## 1. 缺陷

`A/vgic/vgic_sgi.c` 用一把**全局**锁 `sgi_lock` 保护每个 vCPU 的 `sgi_pending`。每段临界区只碰一个 vCPU 的一个字，却让所有 VM 排同一个队（R）。

```mermaid
sequenceDiagram
    participant A as VM0 vCPU（攻击者，不需要直通）
    participant L as sgi_lock（全局）
    participant V as VM1 实时 vCPU（受害者）
    loop 不停
        A->>L: 写 ICC_SGI1R_EL1，陷入后加锁
    end
    V->>L: 自己的中断到期，vgic_flush，vgic_sgi_take
    Note over V: EL2 关着中断，排在每个攻击者 pCPU 后面
    L-->>V: 轮到才能写 LR
```

1. 攻击者：任何 guest 写 `ICC_SGI1R_EL1`，每个目标 vCPU 加锁一次；目标是自己时，随后的 flush 再加一次。
2. 受害者：**每次** `vgic_flush` 都无条件调用 `vgic_sgi_take`，没有待决 SGI 也要排队。实时 VM 的 CNTP、PMU 中断和每次换入都经过它。
3. 票号锁使等待有界：最多排在其他每个 pCPU 的一次持有之后。**不丢中断，只变慢。**

### 1.1 有多大

旧数据（B，`run1.log` B 部分，LDADD，即 RK3588 今天的取票方式；`0x400ea850` 经 nm 核对就是那个镜像的 `sgi_lock`）。guest 循环给自己发 SGI，每格 5 s：

| 同时在跑的 vCPU | pCPU0 每次陷入平均用时（5 s ÷ 陷入次数） | 最长排队 A55 | 最长排队 A76 |
|---|---|---|---|
| VM0 两个（pCPU0、1） | 2.26 µs | 0.2 µs | 没有参加 |
| 加 VM1 两个（pCPU2、6） | 2.49 µs | 1.4 µs | 1.7 µs |
| VM0 三个（0、1、4）、VM1 三个（2、3、6） | 4.73 µs | 3.7 µs | **4.6 µs** |

限制，不能省略：

- 打点代码本身加长了持有，`CNTPCT` 一步是 292 ns。
- 表里各方都是攻击者。**安静的实时 VM 作受害者时的迟到没有测过**，由第 4 节测。
- 第三行比第一行多的 2.5 µs 含总线争用，也含 VM0 自己多出的一个 vCPU；锁占多少未知（I）。

对照：flush 掩码一片之后，实时 VM 一次 CNTP 的 EL2 处理函数平均约 1597（A55）、786（A76）周期，即约 1.2、0.6 µs（B）。所以排队的最坏值可能超过整个处理函数（I）。

**结论：小而有界的隔离缺陷。值得做是因为改动净减代码，不是因为影响大。**

## 2. RED：写产品代码之前先证明 base 失败

T1，加在 `tests/host/vgic_race_test.c`，单线程，确定性：让 VM0、VM1 的 vCPU 各走一遍 SGI（给自己、给兄弟）、`GICR_ISPENDR0`、`GICR_ICPENDR0`、SPI 注入、`vgic_sgi_return`、`vgic_block`、`vgic_restore`，记下 `race_lock_seen` 报告的每把锁的地址；两个 VM 的集合必须不相交，且各多于 8 次（防止空过）。

原型结果（H）：base **失败**，“two VMs take one lock in the interrupt path”，两边各 18 次加锁；改后通过，次数相同。

## 3. 改动

五个函数改用目标 vCPU 的 `arch.spi_lock`，删除静态 `sgi_lock`：

| 函数 | 锁 | 调用处与已持有的锁 |
|---|---|---|
| `vgic_sgi_trap` | `t->arch.spi_lock`，**目标的** | 陷入，无锁；放锁后才 flush、kick、wake |
| `vgic_sgi_take` | `v->arch.spi_lock` | `vgic_flush`，无锁 |
| `vgic_sgi_return` | 同上，查 `lr_clr` 与置位仍在**同一段**内 | `vgic_flush` 撤回循环和放回处，无锁 |
| `vgic_sgi_putback` | 同上 | `GICR_ISPENDR0`，持 `vgic_lock` |
| `vgic_sgi_clear_pending` | 同上 | `GICR_ICPENDR0`，持 `vgic_lock`；`vgic_init`，无锁 |

锁序（R）：

- `vgic_lock → spi_lock` 今天已有（`vgic_spi_follow`、`vgic_spi_clear`、`vgic_spi_state`），不是新边。
- `sgi_lock` 与 `spi_lock` 从不嵌套，所以合并不会自锁；`spi_lock` 仍是叶子。
- `spi_lock` 运行期从不重置，全 0 即未锁，不需要初始化。

改后，没有直通的 VM 在注入路径上不再与别的 VM 共用全局锁（R）。每 pCPU 的 `q_lock`、`hv_timer` 锁仍共用，不在本片。

同步改注释：`vgic_sgi.c` 文件头、`vgic_sgi.h:13,19`、`vgic.c:75,172`、`vgic_v3_mmio.c:126`、`vm.h:221` 和 `spi_lock` 的说明。合入时改 `docs/reference/arm/vgic-injection.md`（32、187、230 行）、`current-architecture.md`（807 行附近）和 kick-storm 的 G4。

设计模式：不引入。这是缩小锁的粒度，没有新结构。

### 3.1 放弃的方案

| 方案 | 为什么不选 |
|---|---|
| 每个 vCPU 新增 `sgi_lock` 字段 | 同 VM 的发送者不必等目标扫 SPI，这点更好。但它移动被钉住的偏移：放在 `fp` 前 `fp` 不再是 0x210（`fp.S` 写死），放在末尾 `vcpu.launched` 不再是 0x6F0（原型上 `check-offsets-target` 失败）。**L4 不达标时的备选** |
| 每个 VM 一把 | 也能隔离，但同 VM 的 vCPU 仍互相排队，还要新字段 |
| 无锁原子操作 | `vgic_sgi_return` 的“查清除记录再置位”不再是一步，被 `ICPENDR0` 清掉的 SGI 会复活 |
| `sgi_pending` 为 0 就不加锁 | 发送者仍排队，还多一条内存序论证 |
| 限制 SGI 陷入的频率 | 惩罚正常 guest，仍是全局锁 |

### 3.2 代价

同一个 VM 里，发送者可能要等目标的 `take()` 扫完待决集合：A55 上约 615 周期（B，无 LPI），有 vITS 的 VM 再多扫 128 个字，未测。~~只影响自己的 VM~~，由 L4 限制。

2026-12-29 订正（评审 M1）：持有时间还随**待决位数**增长，不只是字数，见第 10.3 节。等的是同 VM 的发送者，但它在 EL2 关着中断等，所以与它**共享 pCPU 的别的 VM 也跟着等**。

### 3.3 不许变

投递的中断、次数、优先级顺序；`sgi_pending` 的 RELAXED 读写；`vgic_lr_clr_withdraw` 先于置位；放锁后才 kick；结构布局。

## 4. 门限（先于代码）

同一次上电跑 base 和 final。改自 `rtcntp/green/board/` 的场景：

- **受害者**：实时 VM1，pCPU3（A55）、pCPU4（A76）。每行 10000 次，测“给自己发 SGI”和 CNTP 到期，用 `PMCCNTR` 计周期。
- **攻击者**：VM0，四个 vCPU 在 pCPU0、1、5、6。三种状态：**静**（停在 WFI）、**地板**（循环读 `GICD_CTLR`，照样陷入，只拿自己 VM 的锁）、**风暴**（循环给自己发 SGI）。
- **地板就是理想值**：陷入和总线压力仍在，只少了共用的锁。

两种核分别判定，每条都要两种核达到：

| 号 | 量 | 门限 |
|---|---|---|
| L0，缺陷存在 | base，风暴减地板 | 至少一种核：平均 ≥ 静的 5%，或 p99.9 ≥ 0.5 µs（A55 642、A76 629 周期）。否则见第 8 节 |
| L1，平均 | final，风暴减地板，SGI 与 CNTP 两行 | ≤ 静的 10% |
| L2，尾部 | final，风暴的 p99.9 减地板的 p99.9，SGI 与 CNTP 两行 | A55 ≤ 1284、A76 ≤ 1257 周期（各约 1 µs）；且超过“地板 p99.9 + 1 µs”的样本数，风暴至多比地板多 10 个 |
| L3，平时不变慢 | final 静 − base 静，平均 | ≤ 2% |
| L4，同 VM 的 IPI | 静；VM1 的 vCPU 互发 SGI，每次背靠背两个，两次陷入合起来的平均，两个方向都测；第二个单独打印 | final ≤ base 的 110% |
| L5，正确 | 每行收到的中断 | 10000/10000，不丢、不多 |

- **L2 为什么不看最大值**（2026-12-30，上板之前改，本片还没有任何真机数据）：原文比较两个最大值，每行只靠一个样本。没有攻击者时它也不可靠：`vgicflush/green/board-run/run1.out` 里同一镜像的同一 CNTV 行跑两遍，最大值 A55 1946 与 571、A76 6711 与 2367 周期，相差已超过 1 µs（B）。
  - p99.9 = 10000 个样本升序的第 9990 个，上面还有 10 个。最大值照样打印，不判定。
  - 样本数一条由 p99.9 一条推出（p99.9 达标时超过那条线的至多 10 个），留作读数的核对，不是更严的门限。
- **每行的顺序**：静、地板、风暴、地板、静。每行先跑 64 个热身样本，不记录。
- **两次地板的允许差**：每种核、每一行，平均 ≤ 静的 5%，p99.9 ≤ 0.5 µs（A55 642、A76 629 周期）；超过就停（第 8 节）。L1、L2 减较低的一次，L0 减较高的一次，都取对结论不利的一边；样本数一条也用较低的一次。L3 用两次静的平均。
- **L4 为什么发两个**：第二个最可能碰上目标正在为第一个 flush，正是第 3.2 节的代价。判定用两次的平均；第二个单独慢了多少，报告里必须写。
- L1、L2 没有定成 0，因为总线争用在两种状态下不完全相同；10% 和 1 µs 是估计（I），**看到结果后不许放宽**。
- base 与 final 主频相差超过 1%，这次运行作废。
- 覆盖：两种核都当受害者。与攻击者共享 pCPU 的非实时 VM 走同一段代码，不单独测，只用现有 kick 门禁查功能。
- QEMU 上的时间不判定，只查功能。

## 5. 测试与变异

- **T1**：第 2 节。
- **T2**：`vgic_sgi_return` 将要加锁时，另一个 vCPU 做完整个 `ICPENDR0`；SGI 不得回来。补的是**今天就有的测试缺口**：把 `lr_clr` 的检查移到锁外，抽查的四个测试在 base 上也全部放过。

原型上的结果（H，`runb2.out`；每个测试绑一个 CPU，`vgic_race` 一个种子两轮）：

| 变异 | T1 | T2 | `vgic_race` 随机轮 | `lifecycle_model` |
|---|---|---|---|---|
| `static`：换回全局锁 | 杀 | 过 | 过 | 过 |
| `lookout`：检查移到锁外 | 过 | 杀 | 过 | 过 |
| `clrnolock`：`clear_pending` 不加锁 | 过 | 失败，见下 | 杀 | 过 |
| `sender`：锁发送者而不是目标 | 过 | 过 | 杀（TSan） | 杀 |
| `vcpu0`：总锁 vCPU 0 | 过 | 过 | 杀（TSan） | 过 |
| `trapnolock`：陷入里不加锁 | 过 | 过 | 杀（TSan） | 杀 |

- `vgic_sgi_test`、`vgic_fuzz_test` 放过全部变异，它们不查锁。
- `clrnolock` 让 T2 失败，是因为原型靠 `clear_pending` 学锁的地址，钩子没有触发。正式的 T2 直接用 `&v->arch.spi_lock.next`，并断言钩子触发过。
- 现有的 `case_clear_between_flushes(3)` 自己学锁的地址，改后不改也通过；只需更新注释。

## 6. 预算

- 产品：**净增 ≤ 0 行代码**（原型：删 2 行代码和 1 行注释，10 行替换），注释改动不计。`.text` 原型 −16 字节，`.bss` −16 字节（rk3588）。
- 测试：≤ 80 行，一个提交。文档一个提交。
- 时间盒：**半天**，含上板。到期未完成的记为缺口。

## 7. 门禁

1. 每个提交：`make host-test`、`check-arch-boundary`、`check-offsets-target`、`check-atomics`；qemu_virt、rk3588、x86 stub 构建，0 警告。
2. D：`make test`、`make test-linux`；kick、xvm、PMU 各 5 次。
3. RK3588：第 4 节；两台 Linux VM 到 shell。
4. x86 真机与 DM 不适用：没有改动。

## 8. 停止条件

- **L0 不成立**：不再称它为隔离修复，停下交架构师决定是否只当清理合入。
- **两次地板相差超过第 4 节的允许差**：测量不可信，停，不下结论，也不放宽。
- L4 不达标：改用新字段的备选，重新过关卡①；不放宽门限。
- 需要改 `stage2.c`、ITS 或 `vgic_flush` 的结构：停。
- 发现任何持 `spi_lock` 再调用这五个函数的路径：停，锁序论证不成立。

## 9. 缺口

- G1 `q_lock`、`hv_timer` 锁按 pCPU 共用；`ptdev_lock` 等全局锁仍在直通路径上。不在本片。
- G2 同 VM 的发送者最长等多久，未测。持有时间随目标的待决位数增长：host 上一次 flush 从 193 ns 到 5434 ns（896 个 SPI）。guest 可以自己造成，共享发送者 pCPU 的别的 VM 也受影响。没有测的：ARM 上的时间（L4 只测了没有待决 SPI 的情形）；有 vITS 的 VM 多扫的 128 个字，以及大量 LPI 待决。
- G3 总线与 L2 争用不受此片影响。
- G4 与暂停中的 MSI 改投切片都改 `vgic.c` 附近，后合入的一方要重查 `spi_lock` 的锁序。
- G5 少于千分之一的迟到，本片不判定，只打印最大值和样本数；最坏值的上界靠第 1 节的票号锁论证（R），不靠测量。

## 10. 实现结果

产品 `a50637c0`，测试 `43d1e094`；叠片后是 `b637de3c`、`98fce126`，补丁内容相同。产品的 tree 与上板的 `7ef5376d` 逐字节相同，只改了提交消息，所以真机结果仍有效。产品代码净减 2 行（另去掉 1 行注释），没有新字段、新接口。

### 10.1 锁序复查（R）

逐条读过五个函数的调用处，没有触发第 8 节的停止条件：

- `vgic_sgi_trap`：只从陷入进来，无锁。每个目标一段，放锁之后才 flush、kick、wake。目标是自己时，flush 在放锁之后。
- `vgic_flush`：撤回循环里 `vgic_sgi_return` 与 `spi_lock` 段是 `if/else` 两支；`vgic_sgi_take` 在扫描段之前；放回时两段先后各一次。
- `GICR_ISPENDR0` / `ICPENDR0`：持 `vgic_lock`；`vgic_init` 清空时还没有拿 `vgic_lock`。
- `spi_lock` 之内只读写集合和 `lr_clr`，不拿任何锁。vITS 锁 → `spi_lock`、`vgic_lock` → `spi_lock` 都没有变，也没有同时持两把 `spi_lock`。测试里每次加锁都查这一条。
- 目标关着、换出或正在复位：位照旧留在集合里；`vgic_init` 在目标自己的锁里清空，发送者的读改写不会把旧位写回。`spi_lock` 运行期不复位，`vcpu_arch_destroy` 也只是拿它。

### 10.2 与 `feature/msi-retarget-lock` 的先后

只读对过 `3939871c`：它不改 `vgic_sgi.c`，不新增拿 `spi_lock` 的地方，只让 `vits_msi_vcpu` 不再拿 vITS 锁。`git merge-tree` 无冲突。**后合入的一方**要做：

1. 重查没有代码在 `spi_lock` 内拿 vITS 锁、`ptdev_lock` 或 `vgic_lock`，也没有持 `spi_lock` 调用上面五个函数。
2. 在合并后的代码上重跑 `vgic_race`、`vits` 和 `msi_retarget_race`。本片让前者在 `spi_lock` 内拿任何锁时失败；那一片给同一个夹具头文件 `vgic_race_spinlock.h` 加了钩子。

### 10.3 第 3.2 节的订正

“`take()` 约 615 周期”偏大。那一步的打点还包括 `vgic_sgi_take`、32 轮循环和处理一个待决 PPI（rtcntp 的 `patch.py`，标记 3 到 4）。没有待决 SPI 时，锁内只有 16 个字，每字约 11 条指令：A55 上约 160–220、A76 上约 80–120 周期（I，按反汇编数出，没有测）。

**这只是下限。** 每个待决位还要在锁内查使能、清除记录和优先级，再排进候选（评审 M1）。评审在 host 上测一次 flush：没有待决 193 ns，896 个 SPI 待决 5434 ns（H，x86 主机，只看倍数）。

- guest 在一个 vCPU 上挂约 900 个 SPI，就能让自己的发送者关着中断等这么久；与发送者共享 pCPU 的别的 VM 也要等。所以“只影响自己的 VM”不严格成立。
- 不是新的一类：今天一次 `GICD_ISPENDR` 写就能拿这把锁最多 32 次，SPI 的发送者本来就等同一段扫描。不为它改设计，记在 G2。

### 10.4 上板前的预测（I）

| 号 | 预测 |
|---|---|
| L1 | 0–4%，达到 |
| L2 | −100 到 +300 周期，达到 |
| L3 | −2% 到 +1%，达到 |
| L4 | A55 发送 0 到 +5%，A76 发送 +2% 到 +7%，达到，余量最小 |
| L5 | 全部 10000/10000 |

L4 的依据：第二次陷入至多等目标的一段扫描。按第 1 次上电的数，两次陷入合起来的余量是 A55 142、A76 274 周期，每次都等满整段（没有待决 SPI）也不超过。QEMU 提示的 8–14% 不能照搬：它的 vCPU 是线程，会在锁内被换下。

若仍不达标，最小的办法是把每 vCPU 一把的 SGI 锁放进 `struct vm_arch`（与 `lpi_pend` 一样，不移动 vcpu 的偏移），重新过关卡①。

### 10.5 结果

证据在 `sgilock/green/`，`make test`、OP-TEE、`make test-linux` 在 `2ea9a216` 上跑（产品相同），其余在新提交上重跑（`round3/`）。

- 构建：base、产品、测试三个提交，8 种配置，0 警告；静态检查通过。x86 的 4 个镜像三个提交逐字节相同。rk3588 `.text` −16、`.bss` −16 字节。
- `make host-test`：两个提交各自单独跑，都通过（125 项 PASS）。
- 变异：12 个全部抓到，base 也失败。`wdlate` 由新用例抓到，`nested`（持 `spi_lock` 再调用）由新断言抓到。
- D 上各一次：`make test`、OP-TEE `dm_tee`、`make test-linux`，rc 都是 0。kick、xvm、PMU 在新提交上各 5 次，15 次 rc 都是 0，没有重试。
- 判读脚本 41 份假日志都判对；上板场景 base 与 final 在 D 的 QEMU 上都跑到结束，各 24 行，不丢、不多。

**真机**（第 2 次上电，base、final、linux 同一次；`green/board-run/run2.out`、`board-2.log`），全部达到：

| 号 | A55 | A76 | 门限 |
|---|---|---|---|
| L0，base，SGI：平均；p99.9 | +45.1%；+3520 周期 | +35.8%；+3565 周期 | 5% 或 642 / 629 |
| L0，base，CNTP：平均；p99.9 | +19.6%；+2027 周期 | +15.0%；+1982 周期 | 同上 |
| L1，SGI；CNTP | 0.3；−5.0 周期 | 14.1；6.1 周期 | A55 190.2；163.7，A76 240.7；248.2 |
| L2，SGI；CNTP | −6；−11 周期 | 8；19 周期 | 1284 / 1257 |
| L2 样本数 | 0；0 | 0；0 | 10 |
| L3，SGI；CNTP | −12.3；−6.9 周期 | +7.0；−7.3 周期 | A55 38.3；32.9，A76 48.0；49.8 |
| L4，两次陷入的平均 | 709.9 → 691.6（−2.6%） | 1338.6 → 1355.7（+1.3%） | +10% |
| 第二次单独（不判定） | +1.0% | +0.4% | — |
| L5 | 每行 10000/10000 | 每行 10000/10000 | 全部 |

- L0 减较高的一次地板，L1、L2 减较低的一次，百分比以静的平均为底。
- 预测的偏差：L4 预计 A55 0 到 +5%、A76 +2% 到 +7%，实际都更低；A55 反而快了，原因没有查。
- 两台 Linux VM 都到 shell。

### 10.6 评审

独立只读审查：**PASS**，5 个 minor。

| # | 裁定 |
|---|---|
| M1 代价写小了 | 接受：改提交消息、第 3.2 和 10.3 节、缺口 G2 |
| M2 引用第 1 次上电的数字 | 接受：全部换成第 2 次的 |
| M3 `wdlate` 没有测试抓到 | 接受：加 `case_send_after_clear`。测试共增 95 行，超过第 6 节的 80 行，经批准放宽到 95 |
| M4 第 7 节的 kick、xvm、PMU 各 5 次没有跑 | 接受：已跑，15 次全部通过 |
| M5 真机、评审和门禁的空项 | 已填 |
