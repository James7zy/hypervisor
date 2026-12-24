# 静态 VM：只把留给 DM 的地址转发给 DM

状态：完成（2026-12-24，fix `62d34678`、test `6a357128`）。Jira：HV-1。报告：[ARM：静态 VM 只把留给 DM 的地址转发给 DM](../../reports/2026-12-24-static-vm-forward-window.md)。
来源：2026-12-24-arm-external-abort.md 的已知缺口（实测：静态 VM1 读 0x2000000000，vCPU 停在 BLOCKED_IO，不打日志、不恢复）。

## 问题

用户 VM 访问没有映射、也没有 EL2 设备的地址，一律转发给 Service VM。
静态 VM1 没有 DM 附着时没人应答，vCPU 永久等待。等待本身是有意的（ADR-0038：DM 可以后附着），但只对真正由 DM 提供的设备有意义；任意错误地址也这样等，等于丢掉一个 vCPU。

## 要回答

1. 静态 VM 的 DM 设备今天有哪些地址、在哪里声明（VM1 的设备树、gate 的 DM 参数、vm_config）；hypervisor 知不知道。
2. DM 启动的 VM2：DM 对没认领的地址返回全 1，是否保持不变。
3. x86 静态 VM 走 io_fwd.c 的端口和 MMIO 转发，是否同样会停住；真实 x86 平台上未认领访问返回全 1。
   > 2026-12-24 补：~~走 io_fwd.c 的端口和 MMIO 转发~~ x86 静态 VM 从不转发（`x86_io_forwards` 只对 DM 启动的非实时 VM 为真）：端口读全 1、写丢弃，未认领的 MMIO 停掉 vCPU。
4. ACRN、KVM 的做法。HSM 知道有没有消费者（每 VM 一个），hypervisor 不知道：查消费者会让结果取决于 DM 是否在运行，不可取还是可取？

## 倾向的做法

vm_config 为静态 VM 声明留给 DM 的窗口；窗口外的访问在 arm64 注入外部 abort~~、在 x86 返回全 1~~，不再转发（2026-12-24 补：x86 没改，见「不做」）。窗口内保持等待。没有声明新机制或新 hypercall。

## 验证

QEMU 门禁加 RK3588（最多上电 2 次）。时间盒 1 天。

## 决定（2026-12-24，依据 rk3588-gates/fwin/red/scope.md）

- **D1**：arm64 静态 VM 只在配置声明的窗口内转发；整个访问都落在窗口内才算。窗口外走已有的外部 abort 路径，不转发、不阻塞。
- **D2**：窗口内的语义不变：没有 DM 时等待，DM 后附着时应答（ADR-0038）。
- **D3**：DM 启动的非实时 VM 不变，全部转发。
- **D4**：DM 启动的实时 VM 不转发（它的 DM 不开 io_req 客户端，永远没人应答），与 x86 的 `x86_io_forwards` 一致。这是对原范围的扩大，理由是同一个判定、同一种挂死。
- **D5**：窗口只有 arm64 使用。若 `struct vm_config` 的 arch 部分能放下且不引入新的头文件依赖，就放在那里，否则放通用部分并注明。
- **D6**：窗口与 VM1 设备树中 DM 设备的地址要有自动比对，防止两边改一处漏一处。
- **否决**：查询消费者是否附着。需要新 hypercall，且结果取决于 DM 启动的时机。
- **不做**：x86（静态 VM 从不转发，不会永久等待）；x86 未认领 MMIO 会停掉 vCPU，记为已知缺口。

## 最终做法（2026-12-24）

按 D1–D6 实现。

- D1/D3/D4：`data_abort_mmio.c` 的 `dm_serves(m, ipa, size)` 在 `mmio_forward` 之前判定。DM 启动的 VM：`!rt`；静态 VM：整个访问落在某个窗口内（`ipa >= base && size <= len && ipa - base <= len - size`，不会回绕，size 0 的空窗口不匹配）。不转发就返回 -1，`vmexit.c` 已有的路径打印 fault 行并注入同步外部 abort。
- D2：窗口内照旧发布 io_req 并等待；Linux 门禁的 late DM 一步守住它。
- D5：放在 arch 部分：`struct vm_config_arch` 的 `fwd_win[2]`（`{ uintptr_t base; size_t size; }`），没有新的头文件依赖；x86 的 `vm_config.h` 只删了一句过时的注释。没有复用通用的 `struct vm_dev_window`（scope.md 原型的写法），因为那会把窗口放进通用部分。
- qemu_virt 的 `board.h` 定义 `BOARD_VM1_FWD_WIN`（`0x09010000` 4 B、`0x0b000000` 0x400），`vm_configs.c` 的 SVM 与 Linux 分支的 VM1 都用它；rk3588、x86 不定义。
- D6：两道 host 测试串起来：`stage2_build_test` 核对窗口等于 `HV_HSM_IO_TEST_IPA` 与 DM 布局的两个 virtio-mmio 槽、且在 Stage-2 中未映射；`guest_fdt_compare.py --virtio` 原来就把 DM 布局绑到 VM1 的设备树。没有直接比较窗口和设备树的测试；它也只覆盖 virtio-mmio 节点和 HSM 探针，以后别的种类的 DM 设备漏加窗口不会被抓到。
- arm64 stage-2 的 host 测试改为按 arm64 的 arch 头文件编译 board 表（Makefile）。
- 选用的模式：一个按 VM 类型选择规则的小函数（策略），两个 arch 各一个，不做通用的转发策略钩子。

门禁与 RK3588 结果见报告。
