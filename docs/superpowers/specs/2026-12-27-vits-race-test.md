# vITS / LPI 与直通中断线的多线程测试

- 状态：完成
- Jira：HV-8（追踪与安全）

## 问题

[多线程竞态测试](2026-12-26-host-race-test.md)找到 5 处 vGIC 并发缺陷，但测试里没有 vITS、LPI 和 HW 链接的直通中断线。
这几条路径由直通设备使用，并发更多：设备中断在一个 pCPU 上到来，guest 在另一个 vCPU 上发 vITS 命令、改 LPI 配置表、改路由、做 EOI，同时可能发生 CPU_OFF、复位或解绑。

## 方案

1. 复用已有的线程化框架和清除规则模型，把真实的 `vgic_its.c`、`virq.c`、`ptdev.c`、`irq_owner.c` 接进 `vgic_race_test`。
2. 两条直通 SPI（一条边沿、一条电平，HW=1）由第三个线程（Service VM）随机绑给任一个 VM，再收回；一条设备模型的电平线在 EOI 时重采样。
3. vCPU 0 的 guest 发 vITS 命令：MAPTI、MOVI、DISCARD、CLEAR、INT、INV、INVALL（配置表随时改写）、SYNC、MOVALL，也乱写表；其他 pCPU 同时注入 MSI。
4. `vm_vgic_race_test` 也接上 vITS：复位、销毁再创建期间，设备线程发 MSI，guest 发自己的命令。
5. 找到的缺陷先写定向用例，再修。

## 不做

- arm64 弱内存序；物理 ITS 的行为。

## 新的检查

在原有检查（无数据竞争、不串 VM、清除之后不投、不丢）之上：
- HW=1 的 list register 只链自己 SPI 的那条线；guest 的 EOI 不会 deactivate 别的 VM 现在持有的线；
- 直通线不会卡住：结束时没有一条还 active，绑着的电平线被服务过，没绑的关着；
- 路由（SPI）或映射（LPI）到运行中 vCPU 的中断，不会留在已下线 vCPU 的待决集合里；
- 最后一次 DISCARD 或 CLEAR 之后发出、并且翻译成功的 LPI，一定送达；
- EL2 不映射 guest RAM 以外的东西。

`vm_vgic_race_test` 新增两条：
- 跨复位和销毁，guest 收到的 LPI 一定是它这一次启动里发的；
- 销毁前读到绑定、销毁后才拿到 `irq_lock` 的直通中断，不进 EMPTY 的 VM。

参数：`VGICRACE_OPS`（每线程步数，默认 20000）、`VGICRACE_SEED`（默认取时间）、`VGICRACE_ROUNDS`（默认 4）、`VGICRACE_TRACE`、`VGICRACE_DIRECTED=0`（只跑随机轮）。

## 发现

三处缺陷。交错和修法见[调试记录](../../debug/2026-12-27-vgic-off-pending-msi-lock.md)。

| # | 缺陷 | 后果 | 修复 |
|---|---|---|---|
| V1 | CPU_OFF 只转交 list register 里的副本，自己待决集合里的 SPI / LPI 不管 | 已改路由或已 MOVI 走的中断，要等这个 vCPU 下次 CPU_ON 才送达 | 00b4eec2 |
| V2 | MSI 在 vITS 锁内翻译，锁外才置待决 | DISCARD 或 CLEAR 返回之后 LPI 还会出现，或者出现在 MOVI 刚移走它的 vCPU 上 | 177afc71 |
| V3 | 销毁一结束就放开 VM 的中断源，VM 是 EMPTY | 销毁前读到绑定的直通中断，在下一次创建清零 vGIC 时读它的路由 | 1604c647 |

三处都不跨 VM。V1、V2 是同一个 VM 里中断晚到，或多到一次。V3 的中断最后被属主检查丢掉，guest 看不到；问题是读和清零同时发生。

定向用例（`vgic_race_test`）：
- `case_off_strands_evicted`：改路由后被挤回待决集合的 SPI、MOVI 后的 LPI，在 CPU_OFF 时被转交；
- `case_off_late_raise`：按旧路由置到已下线 vCPU 上的 SPI，到达新目标；
- `case_off_strands_lpi`：LPI 的转交在 vITS 锁内；
- `case_off_hands_once`：CPU_OFF 和迟到的 raise 都看到同一个 SPI 时，只转交一次；
- `case_off_hands_past_off`：三个 vCPU 的 VM 里，转交给另一个也在下线的 vCPU，就沿新路由继续；
- `case_msi_across_its_cmd`：DISCARD 之前翻译的 MSI，DISCARD 返回之后不再置待决；MOVI 之前翻译的，不置到旧 vCPU 上。

`vm_vgic_race_test` 的 `case_raise_after_destroy`：用锁钩子让直通中断在销毁之后才拿到 `irq_lock`，它不能进 EMPTY 的 VM。

## 植入与变异

植入（只跑随机轮；每次尝试至多 40 次背靠背运行，共 10 次尝试；`green/final/plants.txt`）：

| 植入 | 抓到 | 首次失败（ms） |
|---|---|---|
| drained：释放的线不等旧 VM 的 vCPU 检查完，就给别的 VM | 10/10 | 108–1708 |
| nounlink：检查确认了释放，却留着旧的 HW 链接 | 10/10 | 114–1001 |
| itslock：guest 的 GITS 写不拿 vITS 锁 | 10/10（TSan） | 112–279 |
| offactive：CPU_OFF 不 deactivate guest 正在服务的直通线 | 10/10 | 127–3929 |

修复的变异：我在 7e93d9d2 上用 `green/plants/build.sh` 重建，只跑定向用例（`VGICRACE_ROUNDS=0`），记 FAIL 行数。`green/` 里没有这些变异的结果。

| 变异 | 定向 |
|---|---|
| f_noscan：CPU_OFF 不扫待决集合（V1） | 9 |
| f_nolpiscan：只扫 SPI，不扫 LPI | 4 |
| f_noraise：raise 不看 `lr_off` | 4 |
| f_nohad：没取到待决位也转交 | 2 |
| f_hoprec：后续一跳用下一跳 vCPU 的清除记录，不用下线 vCPU 的 | 0 |
| f_lpiunlocked：LPI 在 vITS 锁外转交 | 2 |
| f_nohop：转交给也在下线的 vCPU 时不继续 | 3 |
| f_msiafter：MSI 锁外置待决（V2） | 3 |

f_hoprec 存活：定向用例 0 行，随机轮 20 次（4 轮 × 20000 步）0 次失败，都是我在本机跑的。

## 运行次数

| 运行 | 规模 | 结果 |
|---|---|---|
| 修复前长跑 | 4 轮 × 100000 步，316 次 | 13 次失败：11 次 SPI 滞留，1 次 LPI 滞留，1 次清除之后投递（`red/long/red-long.fails`） |
| 最终代码长跑 | 1 轮 × 100000 步，2 个 worker 各 1250 次 | 0 失败（`green/final/r1.sum`、`r2.sum`） |
| 最终代码的 host-test | 默认参数 | PASS（`green/pc-265ebdaf/host-test.log`，旧哈希，树与 7e93d9d2 相同） |
| `vm_vgic_race_test` 长跑 | 12000 步，2 个 worker 各 250 次 | 合入时跑了约 1 小时 50 分，还没跑完，0 失败 |

中间版本还失败过三次，最终代码上没有再出现：
- `green/long2`：500 次里 1 次“清除之后投递”（种子 702190，SPI 53）。日志里没有写原因。
- `green/long3`、`green/prehop2`：各 1250 次里 1 次“映射走的 LPI 滞留在下线的 vCPU 上”。之后加了沿路由继续转交（推断：就是 f_nohop 去掉的那一段）。

每个提交单独的 host-test：评审在 00b4eec2、177afc71、1604c647 上各跑一次，都是 rc 0；最后一个提交 7e93d9d2 的树（a06f5e5d）由下面的门禁覆盖。

## 验证

- 构建：`green/final/builds.out` 里 arm64、RK3588、x86 SVM / VMX 都 PASS、0 警告，arch 边界检查 PASS（旧哈希，树相同）。
- D 上门禁（`make test`、`make test-linux`、x86 DM SVM / VMX），和 PCI 配置空间随机测试共用一次门禁（7369398d，树 a06f5e5d，与 7e93d9d2 相同；基线 a1a1d746；QEMU 11.1.4）：全部 PASS，没有重跑。日志在 `rk3588-gates/stack/gate/`。
  - `make test`；`make test-linux` 2 次，VM1 重启后内存恢复 4.7 / 4.8 s（上限 15 s）；长跑 1801 s；D 上 host-test 108 PASS。
  - x86 SVM / VMX 的 `test-x86`、`test-x86-linux`、`test-x86-dm`；OP-TEE `tee` 和 `dm_tee`。
- RK3588（ccf33c04，2 次上电，日志在 `rk3588-gates/stack/board/`）：常规回归 PASS。VM1 直通网卡的 MSI-X 绑到 vCPU1 后，下线、上线 12 次，每次下线期间仍有 106–110 个中断由 vCPU0 接手，没有滞留。第一次上电时驱动脚本的统计方法有误（`/proc/interrupts` 不列下线 CPU），改后在第二次上电重跑。

## 已知缺口

1. **弱内存序**：和别的 TSan 测试一样，只看 happens-before。
2. **转交的跳数有上限**：至多 `VCPUS_PER_VM` 跳，每一跳都要碰上一次中途改路由；超过就留在下线的 vCPU 上，等它下次 CPU_ON（`ponytail:`）。
   2026-12-27 补：现在只对 SPI；LPI 只转交一跳，之后的 MOVI 会带走它。见[清除之后仍投递](2026-12-27-vgic-late-clear.md)。
   2026-12-28 补：上限已不存在，SPI 也只搬一次，见[SPI 转交的缺口](2026-12-28-spi-handover-gaps.md)。
3. **f_hoprec 存活**：见上面的变异表。
   2026-12-27 补：已补。那段代码需要；定向用例 `case_clear_later_hop` 杀死这个变异。见[清除之后仍投递](2026-12-27-vgic-late-clear.md)。
   2026-12-28 补：那段代码和用例都已删除，同上。
4. **一次没有查明的“清除之后投递”**：种子 702190，中间版本上 500 次里 1 次；修复前的代码也出现过 1 次。最终代码 2500 次没有再出现，但不能证明已修好，留给下一片查。
   2026-12-27 补：已查明 develop 上有真缺陷，并修复；测试模型也有两处误判。这两次失败各是哪一种，不能断定。见[清除之后仍投递](2026-12-27-vgic-late-clear.md)。
5. **物理 ITS 是假的**：真 ITS 的命令队列和 `SYNC` 时序不在测试里。
6. **两处后续一跳没有用例**：下线时仍在 list register 里的 SPI，以及 LPI，转交后目标也下线时的继续转交。去掉其中任一处，两个竞态测试都还通过。
   2026-12-27 补：已补。SPI 那处并入统一的扫描，有用例；LPI 的后续一跳不需要，已删除。见[清除之后仍投递](2026-12-27-vgic-late-clear.md)。
7. **create 后重新放行**：没有用例断言中断能送进重建的 VM，只有 `hcall_race_test` 检查标志位。
   2026-12-27 补：已补，`vm_vgic_race_test` 里有定向用例。见[清除之后仍投递](2026-12-27-vgic-late-clear.md)。
