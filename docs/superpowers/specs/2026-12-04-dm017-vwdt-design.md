# DM-017：VM 的虚拟看门狗（hypervisor 模拟的 SP805）

**状态**：实现完成，gate 与变异结果见“结果”，等关卡②（架构师）。
**Linear**：H-172（DM-017）。
**架构覆盖**：hypervisor 通用层一个新设备 `dm/vwdt.c`（后端 + SP805 前端），arm64 板级两个常量，DM 的 arm64 设备树一个节点。
gate 覆盖 arm64（`make test-linux`）。AMD / Intel 不在本片（见“后续”）。
**ABI**：不变（1.8）。没有新的 hypercall，也没有新的 DM 选项。
**风险**：R2。新设备本身是 R1，但它的到期路径在定时器中断上下文里调用 `vm_guest_stop`，牵涉调度与 VM 生命周期（复位、暂停确认）。
**不做**：物理看门狗直通；Service VM 的看门狗；x86 前端（i6300ESB）。

## 背景与架构师决定

目标是给实时、功能安全类 VM 一个看门狗。ACRN 的做法是 DM 模拟 PCI 的 i6300ESB（`devicemodel/hw/pci/wdt_i6300esb.c`），第二次超时复位 VM。
H-156 刚让实时 VM 脱离 DM：带 `--rtvm` 时 DM 拒绝一切要它模拟的设备，DM 停住时实时 VM 照常运行。如果看门狗由 DM 模拟，每次喂狗都要陷入 DM，
实时 VM 又依赖上了 DM。所以：

1. **看门狗在 hypervisor 里**：模拟 ARM SP805（`arm,sp805`，PrimeCell id `0x141805`），和 xvisor 一样，也和本仓库 vuart 一样挂在 VM 自己的
   MMIO 总线上。静态 VM、DM 拉起的 VM、实时 VM 用同一份实现。
2. **到期语义按 SP805**（2026-12-28 补：两次到期至少相隔 500 µs，见 [spec](2026-12-28-lifecycle-model.md) D4）：第一次数到 0，若 INTEN 置位则拉中断并重新计数；中断没被清掉又数到 0，若 RESEN 置位则复位 VM，否则继续计数。
3. **复位走现有路径**：`vm_guest_stop(m, VM_LIFELINE_GUEST_RESET)`，与 guest 自己发 PSCI SYSTEM_RESET 完全一样——
   静态 VM（有启动镜像）由 hypervisor 重启（HV-047 `vm_restart`），DM 拉起的 VM 由 DM 收到 lifeline 事件后复位并重新装载（DM-003）。
4. **启用方式**：板级 VM 配置里的 `vwdt_base` / `vwdt_irq`（和 `vuart_base` / `vuart_irq` 同一风格）。qemu_virt 给 VM1 和 VM2；
   DM 拉起的 VM 默认就有（`vm_configs[2]` 的副本带着它），DM 只在设备树里加节点，**ABI 不变**。

## ACRN / xvisor 对照，哪些照搬、哪些不搬

| 参照 | 做法 | 这里 |
|---|---|---|
| ACRN `wdt_i6300esb.c` | DM 模拟 PCI 设备，两级超时，第二级 `vm_set_suspend_mode(VM_SUSPEND_FULL_RESET)` | **不搬位置**：放 hypervisor（决定 1）。两级语义保留 |
| ACRN | 超时值用 DM 进程里的 `acrn_timer`（host 墙钟） | 用 hypervisor 现有的 `hv_timer`（ADR-0041），不新建定时器 |
| xvisor `emulators/watchdog/sp805.c` | SP805 寄存器模型、PrimeCell id、`vmm_manager_guest_reboot_request` | 照搬寄存器集与 id。三处不同：xvisor **忽略 RESEN**（第二次超时总复位），这里按 TRM 只在 RESEN 置位时复位；xvisor 的 WDOGLock 写没实现（`locked` 永远 0），这里实现；xvisor 按 1 µs 一拍计数，这里按设备树的 `apb-clk`（24 MHz）计数，Linux 算出的超时才是真的 |
| SP805 TRM | WDOGINT 是电平 | 设备树写电平（与真实绑定一致），投递按 vuart 的惯例用边沿：每次 WDOGINT 由低变高投一次 `virq_pulse`。见 D3 |

## 决定

### D1 结构：一个后端、一个寄存器前端，都在 `dm/vwdt.c`

- **后端**：每 VM 一个 `struct vwdt`（按 `vm->id` 下标的 static 数组，vuart 的写法），里面一个 `hv_timer`。计数器不真的递减：记下上次重装的
  `cpu_arch_now()`，截止时间 = 起点 + `(LOAD + 1) × CNTFRQ / 24 MHz`；读 WDOGValue 时反算。
- **前端**：SP805 寄存器：LOAD、VALUE、CONTROL（INTEN / RESEN）、INTCLR、RIS、MIS、LOCK（`0x1ACCE551` 解锁，其余值上锁，上锁后其他写忽略）、
  `0xFE0–0xFFC` 的 PrimeCell id。集成测试寄存器读 0 写忽略。
  - 写 LOAD：计数器从新值重装（在运行时）。
  - CONTROL 的 INTEN 0→1：从 LOAD 重装并开始计数；1→0：停表，VALUE 冻结在当前值。
  - 写 INTCLR：清中断并从 LOAD 重装（Linux 的喂狗就是 LOAD + INTCLR）。
- 页不进 Stage-2：`dev_config_valid` 拒绝和 vwdt 页重叠的设备窗口（与 vuart 页同一条规则），所以每次访问都陷入。DM 拉起的 VM 访问时，
  总线上有这个区域，不会转发给 DM。
- 中断线在启动时由 `vwdt_init` 以 `VIRQ_SRC_HV` 认领（与 io_req upcall 同一来源：都是 hypervisor 自己的线），DM 的 `dm_lines_off` 不会释放它，
  DM 与直通也抢不走。
- x86 的 i6300ESB 以后是第二个前端，复用同一个后端（两级超时、`vm_guest_stop`）。本片不为它预留接口；后端函数已经与寄存器解码分开。

### D2 锁与到期回调

- `vwdt.lock` 保护全部设备状态，并且横跨回调（ADR-0041 HV-042/AMD C 修订的规则：回调会改自己的状态，就要拿自己的锁跨过回调和 del）。
  `hv_timer_add` 只在锁内调用：MMIO 处理在写寄存器的 vCPU 所在 pCPU 上，回调在定时器到期的 pCPU 上。
- 回调先判断这次到期是否过时：INTEN 已清、定时器已被重新挂上（`pcpu != IDLE`）、或者 `now < deadline`（别处已重装），都什么也不做。
  第二次超时决定复位时，同时清 INTEN、VALUE 冻结为 0（TRM：WDOGRES 后计数器停止），所以晚到的重复回调不会再复位一次。
- VM 没有任何 vCPU 在开（guest 已经自己关机或复位）时，回调什么也不做，也不再挂定时器。
- `virq_pulse`、`printk`、`vm_guest_stop`、kick 都在**锁外**做（spinlock.h 的规则：设备锁不跨控制台输出和跨核 kick）。锁外调用安全的理由：
  定时器总挂在该 VM 的某个 pCPU 上（MMIO 写发生在该 VM 的 vCPU 上，回调重挂在原 pCPU），回调运行时这个 pCPU 不在安全点，VM 不可能已经
  静止，更不可能已被 reset / destroy / 重建。
- `vwdt_reset` 在 create / reset / destroy 里与 `vuart_reset` 并列调用（持生命周期锁）：删定时器、回到复位值。锁序 `lc_lock → vwdt.lock`；
  回调从不拿生命周期锁。

### D3 中断：边沿投递

WDOGINT 是电平信号，但这里只在它由低变高时投一次边沿（`virq_pulse`）：第一次超时置 RIS 时，或 RIS 已置位时 INTEN 从 0 变 1。
理由：MMIO 写和定时器回调可能在两个 pCPU 上同时改电平；如果投递在锁外按电平做，“拉高”和“拉低”可能乱序，线会卡在高电平。
边沿没有顺序问题，guest 的处理函数用 WDOGIntClr 清掉设备状态即可，不需要 resample。vuart 的 PL011 也是这样（设备树写电平，投递用边沿）。
Linux 的 `sp805_wdt` 根本不申请这条中断。

### D4 复位：`vm_guest_stop` 加一次自 kick

`vm_guest_stop` 假定调用者在自己 vCPU 的退出路径上，所以不 kick 本 pCPU。定时器中断不是退出路径：如果被打断的正是这个 VM 的 vCPU，返回后
它会在已经标记 OFF 的状态下继续跑。所以回调在 `vm_guest_stop` 之后 `cpu_arch_kick(current_vcpu_id())`：本 pCPU 随即收到与远端相同的 kick，
kick 处理分支看到 vCPU OFF 就 `hv_restore` 回调度循环；静态 VM 的重启请求则在那里确认暂停，随后 vCPU0 的 pCPU 运行 `vm_restart`。
没有改 `vm_guest_stop` 本身，PSCI 与 x86 0xCF9 的路径不受影响。

### D5 启用与地址

| 项 | 值 | 理由 |
|---|---|---|
| IPA | `0x090c0000`，4 KB | QEMU virt 没有用（secure GPIO `0x090b0000` 之后、io_req 页 `0x09100000` 之前）；DM 布局里在 RTC 与 virtio 之间（`_Static_assert`） |
| 中断 | SPI 10 = INTID 42 | QEMU virt 用到 SPI 9（ACPI GED），16 起是 virtio-mmio；DM 布局里在 PCI INTx（3–6）与 virtio（65 起）之间 |
| 时钟 | `apb-clk`（24 MHz），`clock-names = "wdog_clk", "apb_pclk"` | 沿用现有节点；Linux 用第一个时钟算 LOAD |
| 哪些 VM | VM1、VM2（`VM_VWDT_CONFIG`） | Service VM 不给：它的复位就是整机复位（HV-047 不允许 VM0 带启动镜像） |

- 静态 VM1：设备树来自 `guest/qemu_virt.dts`，节点放在 `#if HV_VM != 0` 里。
- VM2：DM 的 `fdt.c` 在 `pl011` 之后、`if (!dt->rtvm)` 之前写节点，所以实时 VM2 的最小树里也有它。`guest_fdt_compare.py` 照常把 DM 的节点和
  DTS（HV_VM=2）逐字比对；`--host` 检查的节点表多一项。
- `stage2_build_test` 检查 `vm_configs[2]` 的 `vwdt_base / vwdt_irq` 等于 DM 布局，且这一页没有映射。

### 设计模式（GoF）检查

- **Adapter**（采用）：SP805 寄存器前端适配到两级超时后端，与 vuart 的 PL011 / 16550 前端（HV-053）同一形态；i6300ESB 是将来的第二个 Adapter。
  本片只有一个前端，所以没有函数指针表，只是在文件里把寄存器解码和计数逻辑分开。
- **Facade**（复用）：`vm_guest_stop` 已经把“静态 VM 由 hypervisor 重启、DM 拉起的 VM 由 DM 复位”藏在一个入口后面，直接调用，不再造复位策略。
- **Observer / Command**（复用）：`hv_timer` 的回调就是现成的命令对象，不新建定时器或事件机制。
- **State**（放弃）：停止 / 第一级计数 / 第二级计数 / 已复位，用 `ctrl.INTEN` + `ris` 两个字段就表达完整，State 对象只会加间接层。
- **Strategy**（放弃）：“到期后做什么”只有两种（拉中断、复位），由 RESEN 一位决定，不需要策略对象。

## 时序

```mermaid
sequenceDiagram
    participant G as guest（sp805_wdt）
    participant W as dm/vwdt.c
    participant T as hv_timer（本 pCPU）
    participant L as vm_guest_stop
    participant R as 复位方（hypervisor 或 DM）
    G->>W: LOCK 解锁，LOAD，INTCLR，CONTROL=INTEN|RESEN
    W->>T: hv_timer_add（now + (LOAD+1)·CNTFRQ/24MHz）
    loop 喂狗
        G->>W: LOAD + INTCLR
        W->>T: 重装截止时间
    end
    Note over G: 不再喂狗
    T->>W: 第一次到期：RIS=1
    W->>G: virq_pulse（SPI 10）
    W->>T: 重装
    T->>W: 第二次到期，RIS 仍为 1，RESEN=1
    W->>W: 清 INTEN，VALUE=0（计数停止）
    W->>L: VM_LIFELINE_GUEST_RESET（锁外）
    W->>W: cpu_arch_kick(本 pCPU)
    alt 静态 VM（有启动镜像）
        L->>R: 暂停 + 重启请求，vCPU0 的 pCPU 运行 vm_restart
    else DM 拉起的 VM（含实时 VM）
        L->>R: lifeline 事件 → DM：pause、vm_reset、重新装载、启动
    end
    R->>W: vwdt_reset（生命周期锁内）
```

```mermaid
classDiagram
    class vm_config {
        uintptr_t vuart_base
        u32 vuart_irq
        uintptr_t vwdt_base
        u32 vwdt_irq
    }
    class vwdt {
        spinlock lock
        u32 load
        u32 ctrl
        bool ris
        bool locked
        u32 frozen
        u64 start
        hv_timer timer
    }
    vwdt ..> vm : vwdts 数组按 vm.id 下标
    vwdt --> hv_timer : 内嵌，回调 vwdt_fire
    vwdt ..> mmio_bus : vwdt_init 注册 vwdt_base 的一页
    vwdt ..> virq : VIRQ_SRC_HV 认领、virq_pulse
    vwdt ..> vm_lifecycle : vm_guest_stop；被 vwdt_reset 调用
```

## 测试

- host（`make host-test`）：
  - 新增 `vwdt_test`（假的 `hv_timer`、时钟、virq、`vm_guest_stop`）：PrimeCell id、复位值、INTEN 前不计数、截止时间与 VALUE 的换算、LOCK、
    第一次到期拉线并重装、过时回调无动作、INTCLR 重装不拉线、第二次到期复位（事件、自 kick、计数停止）、重复回调只复位一次、`vwdt_reset`、
    RESEN 清零时只拉一次线且一直计数、停表冻结 VALUE、INTEN 重新打开时线再升起、guest 已关机时不复位。
  - `vm_lifecycle_test`：create / reset / destroy 都调用 `vwdt_reset`，次数与 `vuart_reset` 相同。
  - `stage2_build_test`、`guest_fdt_compare`（DTS 与 DM 的看门狗节点逐字相同，`--host` 节点表）。
- arm64 Linux gate（`make test-linux`）：
  - DM-014 段：普通 VM2 的设备树多 `watchdog@90c0000`。
  - 实时 VM2 段（H-156 之后、DM SIGSTOP 之前）：
    1. 树里有 `watchdog@90c0000`；`insmod watchdog.ko sp805_wdt.ko`，`/dev/watchdog0` 出现，`90c0000.watchdog` 的驱动是 `sp805-wdt`。
    2. RESEN 清零：后台用 `mmio_peek` 写 LOAD=1M 拍（约 44 ms）、CONTROL=INTEN，1 s 后读 CONTROL/RIS/MIS = 1/1/1，再停表。这段时间控制台在
       EL2 shell，VM2 收不到别的线：EL2 `stats` 的 LINE 列在窗口前后正好 +1。没有复位。
    3. `watchdog -T 4 -t 1` 喂 8 s：没有复位。
    4. `killall -9 watchdog`（没有 magic close，内核不再喂）：hypervisor 打印 `[hv] vwdt: VM2 timed out twice - reset`，用时在 1–10 s 内；
       DM 日志多出 `reset by the guest` 和第二次 `started`，VM2 回到 shell。
  - 静态 VM1 段（HV-047 的 reboot 之前）：`watchdog -T 2 -t 1` 喂 3 s 不复位；kill 后 `[hv] vwdt: VM1 timed out twice - reset`、
    `[hv] VM1 rebooted from its boot image (0)`，shell 回来。
- 门禁不新增 `make test` 裸机场景：host 测试已覆盖寄存器语义，静态与 DM 两条复位路径都在 Linux gate 里端到端跑过；裸机场景要给 SVM profile
  另配看门狗与启动镜像，不划算。

## 镜像

钉住的 Image（`b0ddd04b`）不变。它没有 `CONFIG_WATCHDOG`，所以看门狗核心和 SP805 驱动从现有构建树编成外部模块
（`hv-artifacts/h172/wdt-mod/`：`watchdog_core.c`、`watchdog_dev.c` 合成 `watchdog.ko`，加 `sp805_wdt.ko`，
`-DCONFIG_WATCHDOG_OPEN_TIMEOUT=0`，vermagic `6.12.103-hv+`）。initramfs 只加两个模块并换 `/hyper-dm`（顶层与 `vm2/initrd.cpio.gz`
都加模块）。基底是 H-284 的 initramfs（`8d41d4d1`，保留它的 hsm.ko、hsm_test）。x86 镜像不变（x86 的 DM 没有改动）。

| 产物 | sha256 |
|---|---|
| `hv-artifacts/h172/initramfs.cpio.gz`（`linux-gate.sha256` 第 2 行，合入时换到 `/tmp/initramfs.cpio.gz`） | `636abd4a3d9e04dc51ea0515577d4f0319d4fa46a2b8cb38a85b09f7b83c1c63` |
| 其中的 `vm2/initrd.cpio.gz` | `01c83459edba1ccfa2029cbe024d4d716b6d61eed5fbff0c6d3fe1241c709931` |

## 结果

`make test-linux`（`LINUX_INITRD` 指向上表的镜像）：

```
DM-017/ARM: real-time VM2: sp805_wdt bound, /dev/watchdog0; RESEN clear: ctrl/RIS/MIS 1/1/1 after 1 s,
  VM2 LINE 13936 -> 13937, no reset; kicked 8 s against 4 s, no reset; kicks stopped -> hypervisor reset
  in 4.0 s, DM restarted it, shell back
DM-017/ARM: static VM1 kicked 3 s against 2 s, no reset; kicks stopped -> hypervisor reset in 2.0 s,
  rebooted from its boot image, shell back
Linux XVM PASS
```

`-T 4` 下 Linux 写的 LOAD 是两秒一级，停止喂狗后 4.0 s 复位，与两级相符。gate 里随之改的两处：VM1 多了一次 lifeline 事件
（看门狗复位 seq 1，HV-047 的 reboot 变成 seq 2，HSM-002 看到的关机是 seq 3）；看门狗段之后 pCPU2-3 的 trace 缓冲已满，
DM-013 的取样窗口之前先排空一次（与 HSM-003 之前的做法相同）。

变异（`vwdt_test`，每个只跑一次，改的是副本，源文件未动）：

| 变异 | 结果 |
|---|---|
| 第二次超时不复位 | FAIL（stops、kick 断言） |
| 忽略 RESEN（总是复位） | FAIL（RESEN 清零段复位了） |
| INTCLR 不重装 | FAIL（喂狗后截止时间不变） |
| 第一次超时不拉线 | FAIL（pulses） |
| 去掉自 kick | FAIL（kicks == 1） |
| PeriphID0 错 | FAIL（id 断言） |
| 去掉“定时器已重挂”过时判断 | FAIL（新增的过时回调断言） |
| 忽略 LOCK | FAIL（上锁后 CONTROL 被改） |

## 后续（已知缺口）

- **AMD / Intel**：x86 前端（i6300ESB，PCI 设备，ACRN 的做法）没有做。后端可复用；x86 上 hypervisor 没有 PCI 配置空间模拟（HV-037），
  所以前端要么等 HV-037，要么改用一个 MMIO / 端口型的看门狗（ACPI WDAT）。
- 看门狗按墙钟计数，VM 被 Service VM 暂停时也在走（真实硬件同样如此）。暂停太久会触发一次复位事件。
- 实时 VM 的 DM 已经退出（H-156 的“留下运行”）时，看门狗复位只把 VM 停下并发一个没人收的 lifeline 事件，VM 停在全部 vCPU 关闭的状态，
  需要 Service VM 收拾——与 guest 自己 reboot 的结果相同。
- Service VM 没有看门狗。
- 没有 `CONFIG_WATCHDOG_SYSFS`（模块没有 sysfs 属性），也没有中断处理（Linux 的 sp805_wdt 本来就不申请中断）。
