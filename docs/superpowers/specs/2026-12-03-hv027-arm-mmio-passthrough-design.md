# HV-027/ARM：无 DMA 设备的 MMIO 直通

**状态**：实现完成，待关卡② 审查（2026-12-03）。
**Linear**：H-233（HV-027/ARM）。**架构覆盖**：只有 ARM（qemu_virt）。AMD 的 HV-027 已经由 PCI BAR 直通完成（[HV-027/AMD spec](2026-12-02-hv027-amd-bar-design.md)），Intel 还没有后端。
**时间盒**：1 天（12-03 → 12-04）。到期没做完的部分记成已知缺口。

## 现状（`git grep` 核实）

- **授权表已经有了**（XL-003/ARM）：`struct vm_config.dev_win[VM_MAX_DEV_WIN]`。`stage2_build()` 把每个窗口以 identity、Device-nGnRE、RW、XN 映射进该 VM 的 Stage-2，设备区其余地址不映射。`VM_MAX_DEV_WIN = 2`，注释写明第二个槽位就是留给 HV-027 的第一个直通设备。
- **未授权访问的处理已经有了**：Service VM 访问 → `[hv] s2 fault` 后 park 当前 vCPU；用户 VM 访问 → 按 HV-023b 转发给 Service VM。`s2bounds` probe 3 已经在 virtio-mmio 页上证明“读得到自己的窗口，读别人的窗口会 fault”。
- **配置期校验已经有了**：`dev_config_valid`（build 和 self-check 共用），不合法返回 `S2_EINVAL`，一个映射都不装，VM 不运行。
- **缺口一**：QEMU virt 的 PL061 在 `0x09030000`，落在 PL011 所在的 2 MB 块 `[0x09000000, 0x09200000)` 里。`dev_config_valid` 对有 vuart 的 VM 拒绝整个 2 MB，所以 PL061 授权不出去。可是这个块里 hypervisor 真正提供服务的只有两处：
  - vuart 页：`vuart_bus_init` 在 `vuart_base` 注册 `0x1000` 字节；
  - Service VM 的 io_req 页：`stage2.c` 映射到 `BOARD_IO_REQ_IPA + id * 4 KB`。

  块里其余地址在 MMIO 总线上没有注册。
- **缺口二**：XL-003 把“跨 VM 的窗口独占”列在“不做”里，理由是还没有直通设备。现在有了。
- **没有任何配置**把真实的非 DMA 设备授权给某个 VM。

## 决定

1. **冲突规则从 2 MB 收窄到 hypervisor 真正提供服务的地址**。窗口不能碰：
   - GIC 的 2 MB 陷入窗口，不变。GICR 帧的编译期断言依赖它，这个块里也没有别的设备；
   - 本 VM 的 vuart 页 `[vuart_base, +4 KB)`，`vuart_base != 0` 时才检查；
   - io_req 页 `[BOARD_IO_REQ_IPA, + NR_VMS × 4 KB)`。只有 Service VM 映射这些页，但统一地址图下对每个 VM 都禁止：更简单，也不需要在这里判断谁是 Service VM。

   原来的 2 MB 规则只是保守的近似，现在换成精确的地址，这就是“和模拟设备共用一张地址分配表”。表的条目是板级和配置常量，校验只在 `dev_config_valid` 这一处做，所以冲突在配置期（VM 建表时）就被拒绝。
2. **一个窗口只能有一个属主**：一个 VM 的窗口不能和其他 VM 的窗口重叠，按 `arch.vmid` 区分 VM（host 测试用的是配置副本，不能比较指针）。这一条推翻了 XL-003 “不做”里的跨 VM 独占那一项：直通设备出现后，两个 VM 拿到同一个物理设备就是隔离漏洞。动态授权仍然没有，所以检查留在静态配置这个入口。
3. **配置**：`board.h` 新增 `BOARD_SVM2_PT_MMIO = { 0x09030000, 0x1000 }`，作为 `svm_xvm2` profile 中 VM1 的第二个 `dev_win`。`vm_configs.c` 里用 `#ifdef` 包起来，和 `BOARD_SVM2_PT` 是同一种写法：x86 的 board.h 不定义它，所以通用代码不变。设备地址写在板级头文件里，不写进 `vm_configs.c` 字面量。
4. **中断不直通**：PL061 的 SPI 39 可以复用 `pt_spi`，但票面不要求，验收也用不到。

### GoF 对照

没有新模式。授权表沿用 XL-003 的配置表驱动（`vm_configs[]`），冲突检查沿用同一个校验函数。考虑过并放弃了“地址分配器 / 注册表”的形态（模拟设备和直通设备都去一个对象里申请区间）：今天的模拟地址全是编译期常量，分配器只会把这些常量再写一遍。等到动态授权（运行期给 VM 加设备）出现时再评估。

```mermaid
sequenceDiagram
    participant VM0 as VM0（s2bounds probe 4）
    participant HV as EL2
    participant VM1 as VM1（mmio_pt）
    participant GPIO as PL061 0x09030000
    Note over HV: stage2_build：VM1 的 dev_win[1] = PL061，VM0 没有
    VM0->>HV: 读 0x09030000（Stage-2 未映射）
    HV-->>VM0: s2 fault，park VM0 vCPU0
    Note over VM1: 等 300 ms（与 VM0 共享 pCPU0）
    VM1->>GPIO: 读 PeriphID、写/读 GPIODIR（不陷入）
    VM1->>HV: HC_GUEST_DONE
```

## 不做

- **DMA 设备**（HV-028），**中断直通**（HV-019 的 `pt_spi` 可以直接用）。
- **Linux profile**：guest DTS 里没有 PL061，也没有门禁需要它；Linux VM 用直通设备时再加 DTS 节点和配置。
- **超过两个窗口**：`VM_MAX_DEV_WIN` 的 `shortcut:` 注释保持不变，第一个直通设备正好用掉 VM1 的第二个槽位。
- **和 DM 模拟地址的冲突**：用户 VM 的窗口如果盖住了 DM 打算模拟的地址，那段访问就不会再转发给 DM。DM 的地址是运行期由 DM 决定的，hypervisor 在配置期不知道；今天只有 post-launched 的 VM2 有 DM 设备，而它没有窗口。
- **动态授权、真机（RK3588）**：真机要换板级地址，并重新看 PL011 所在块里还有哪些设备。

## 验证

- **host-test**（`stage2_build_test`，Linux 和 svm 两个变体）：
  - 和 vuart 同处 2 MB 块的窗口（`UART + 0x40000`）被接受，只映射这一页，vuart 页不映射，self-check 通过；
  - vuart 页、最后一个 io_req 页作为窗口被拒绝，且不装任何映射；
  - svm 变体：VM1 的配置里确实有 PL061；另一个 VM 申请同一页被拒绝；VM1 自己（同 vmid）可以。
- **QEMU 新场景 `test-qemu-mmio-pt`（进 `make test`）**：
  - `svm_xvm2` profile。VM0 运行 `s2bounds` probe 4，读 PL061 页，应该 `[hv] s2 fault … vm=0` 后被 park；
  - VM1 运行新 case `mmio_pt`：等 300 ms，读 PL061 的 PrimeCell PeriphID（`0x61 0x10 0x04 0x00`，证明读到的是真设备），写 `GPIODIR = 0xA5` 再读回，最后清零；
  - 禁止 `SVM: s2bounds SURVIVED`。
- **变异**：每个新检查各破坏一次，确认门禁失败（结果见下文）。
- **既有门禁**：`make test`、`make test-linux`。`vm_configs.c` 是 x86 也会编译的通用代码，所以再跑 `make test-x86`。

## 结果

| 检查 | 结果 |
|---|---|
| `make host-test` | 通过（exit 0）；`stage2_build` Linux 18432 条断言、svm 15060 条，0 失败 |
| `test-qemu-mmio-pt` | 通过；VM0 `s2 fault: vCPU0 ipa=0x9030000 fsc=0x7 … vm=0`，VM1 两行 PL061 检查都通过 |
| `make test`（4 项静态检查 + 35 个 QEMU 场景） | 通过（exit 0）。唯一的 `FAIL` 行是 `pause-fault` 有意设置的反向判据，随后是 `PASS: rejected PAUSE failed the oracle` |
| `make test-linux` | 通过（exit 0，`Linux XVM PASS`） |
| `make test-x86` | 通过（exit 0）；boot、svm、lifecycle、npt、uart、mmio、irq、pt、pt-absent 全部 PASS |
| 变异 M1：去掉 VM1 的 PL061 授权 | QEMU 失败：VM1 的访问被转发给已经 park 的 VM0，一直没有返回；host-test 编译失败 |
| 变异 M2：恢复 PL011 的 2 MB 规则 | QEMU 失败：`VM1 table build failed (-1)`；host-test 失败（`UART + 0x40000` 被拒绝） |
| 变异 M3：去掉 vuart 页检查 | host-test 失败（vuart 页窗口被接受） |
| 变异 M4：去掉 io_req 页检查 | host-test 失败（io_req 页窗口被接受） |
| 变异 M5：去掉跨 VM 独占检查 | host-test 失败（VM0 拿到 VM1 的 PL061） |
| 变异 M6：VM0 也配置 PL061 | QEMU 失败：`VM0 table build failed (-1)`，被独占检查拒绝 |
| 变异 M6b：VM0 也配置 PL061，并去掉独占检查 | QEMU 失败：VM0 读到了设备，打印禁止行 `SURVIVED`，没有 `s2 fault` |
