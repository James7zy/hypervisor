# ARM：guest 访问没有设备的地址时，注入同步外部 abort

状态：完成（fix `cb0ffb14`、test `11985c51`；门禁、RK3588 结果和已知缺口见[报告](../../reports/2026-12-24-arm-external-abort.md)）。Jira：HV-1（CPU 虚拟化与 VM 管理）。来源：vmexit.c `handle_exit` 的 EC_IABT_LOW / EC_DABT_LOW 分支；2026-12-01-xl003-arm-device-windows.md 的已知缺口；2026-12-13-arm-sysreg-undef.md「不注入 abort：目前没有需要的地方」。

## 问题

guest 访问一个没有映射、也没有模拟设备的 IPA 时，hypervisor 打印一行，然后永久停掉这个 vCPU。
真实硬件上总线返回外部 abort，Linux 只杀掉出错的进程（SIGBUS）或让内核打印 oops；KVM 同样注入 abort。
后果：VM 里一个有权限的进程读错一个物理地址（/dev/mem、写错的设备树、探测不存在的设备），整个 vCPU 就没了，VM 随之卡死。

## 要回答

1. 今天哪些 guest 访问会走到停掉 vCPU 这条路：未映射 IPA、只读页写入、直通窗口之外、ISV=0 解码失败、取指 abort、Stage-1 页表遍历（S1PTW）落在未映射 IPA。
2. 每一类按架构应当是什么：数据 / 指令同步外部 abort、FAR 与 ESR 怎么填、EA 位、S1PTW 的层级编码。
3. 哪些仍应停掉 vCPU，例如 guest 的异常向量本身不可取时会无限循环。

## 倾向的做法

- 复用 `inject_undef` 已有的两个纯函数（向量选择、PSTATE），另写 ESR / FAR。
- 仍然打印（限流），不静默。
- 对其他 VM 和 hypervisor 的隔离不变：访问照样不放行。

## 验证

QEMU 门禁加 RK3588（最多上电 2 次）。Linux 里用一个越界物理地址读触发：进程收到 SIGBUS，vCPU 和 VM 继续工作。

## 时间盒

1 天。x86 的对应行为（EPT/NPT 违例）只记录现状，不在本片。

## 决定（2026-12-24，RED 1eb31cbe 之后）

复现：VM0 读 IPA 0x20_0000_0000 后 vCPU1 永久停掉，21 s 后 VM 内 RCU stall；静态 VM1 走 io_req 等待，连日志都没有。

- **D1**：mmio_handle_data_abort 返回失败的访问~~一律~~注入同步外部 abort（FSC 0x10；范围见「审查后修订」的 D1 收窄）。访问不执行，Stage-2 不变。
- **D2**：编码按 RED 的 `guest_sea_esr`。EC 按来源 EL；IL 照陷入值；WnR 只在非 S1PTW 的数据 abort 保留；其余 ISS 位为 0；FAR_EL1 = FAR_EL2。
- **D3**：仍停掉 vCPU 的~~只有一种~~（审查后又加了「D1 收窄」那一类）：取指 abort 且 FAR 落在 guest 自己的向量表里。否则每次注入回到同一个 fault，永远不执行 guest 指令。
- **D4**：CM=1 的缓存维护指令照 KVM 跳过，不注入。
- **D5**：fault 日志按 VM 计数限流（前 8 条，之后每 1024 条一条）。guest 自己重启不清零，否则能反复刷屏；槽位给新建的 VM 时清零，新 VM 的第一条必须打印。
- **D6 不做**：静态 VM1 没有消费者时一直等待（ADR-0038 的语义，DM 可以后附着），记为已知缺口；SError、AArch32、x86 不动。
- **模式**：复用 `inject_undef` 的结构，两者共用进入 EL1 的部分；不引入新抽象。

## 审查后修订（2026-12-24）

- **D1 收窄**：只有 Stage-2 translation、permission、address-size 三类 fault 才注入。其他状态码（真正的外部 abort、TLB conflict、access flag、对齐、不支持的原子访问）guest 造不出来或说明硬件 / hypervisor 自己有问题：仍停掉 vCPU，日志不限流。
- **D4 扩展**：只读页上 CM=1 的 permission fault 也跳过，同 KVM。
- **D5 说明**：guest 重启后计数（2026-12-24 补：现在是两个，见下面「停掉一类的日志也限流」）不清零，所以重启后的第一条可能不打印；这是为了防刷屏的有意取舍。
- **停止竞争**：vCPU 已不在运行状态时不打印、不注入。
- **已知形状**：向量能取到、但第一条指令就数据 abort 的 guest 会反复 abort，与真实硬件相同；它可以被抢占，只消耗自己的时间片。
- **停掉一类的日志也限流**：对齐（0x21）和不支持的原子访问（0x35）guest 可以用 Device 映射造出来，再配合 CPU_ON 循环就能刷屏。停掉的这一类单独计数，同样前 8 条、之后每 1024 条一条，不占用注入一类的额度。
- **第 0 级 fault（0x04）**：IPA 超过 39 位时是否报这个码，以 D 上实测为准；若是，归入 guest 造成的一类。
  - 2026-12-24 补：实测是。D 和 RK3588 上读 `0x8000000000` 都报 `fsc=0x4`；第一版 fix `4855f19b` 因此丢了 vCPU1（`green3/probe-l0-4855f19b.log`）。现在 translation 是 0x04–0x07、permission 是 0x0C–0x0F。两轮审查和测试都没发现，是写文档时对照代码发现的。

## 最终做法（cb0ffb14 / 11985c51）

- `abort_classify` 加 `guest_sea`（translation 0x04–0x07、permission 0x0C–0x0F、address size 0x00–0x03）和 `cmo_skip`。
- `handle_exit` 的 EC 0x20/0x24 分支：先 `data_abort_report`；不是 `guest_sea`、或者 `guest_sea_loops` 成立时 park；否则写 FAR_EL1，`inject_sync(regs, guest_sea_esr(...))`。
- `inject_undef` 的主体抽成 `inject_sync`，两者共用进入 EL1 的部分。
- 限流：`abort_report_prints(vm, guest_sea)`，两个计数 `fault_reports`（注入那一类，向量表停掉的也在这里）和 `fault_parks`（其他停掉的），原子加，`vm_create` 成功时清零；重启、复位、destroy 都保留。
- `mmio_forward` 输掉与停 vCPU 的竞争时 `hv_restore()` 退回，不打印、不注入。
- `check_s2perm_output.py` 要求恰好两行（探针的 fault 加向量取指）。
- x86 `svm.c`、`vmx.c` 只改了注释。
- 只有 fix 一个提交时 host-test 不过，fix 加 test 一起通过。
