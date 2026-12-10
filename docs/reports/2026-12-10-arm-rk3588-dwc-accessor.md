# ARM：RK3588 的 DesignWare 配置访问器（2026-12-10）

HV-292（RK3588 PCIe 端点经 SMMU-600 直通，真机）的切片 2a：把切片 2 里不碰硬件的部分先做完，不需要板子。
spec：[2026-12-10-hv292-rk3588-pcie-pt.md](../superpowers/specs/2026-12-10-hv292-rk3588-pcie-pt.md) 的“切片 2a”。

## 做了什么

- **`guest/pci_dwc.c`**：RK3588 没有 ECAM，这里实现 `pci_cfg_read` / `pci_cfg_write`。
  - 根端口（总线 0x40 dev 0 fn 0）直接读写 DBI。
  - 总线 0x41 的 dev 0 经 iATU 出站区域 1 访问：该区域一次编程为 CFG0，目标 `0x41 << 24`，窗口 512 KB。
  - 其余 BDF，以及 `pci_dwc_start()` 之前的所有访问，一律视为不存在：不读写任何寄存器，因为控制器的时钟可能还关着。
  - `pci_dwc_start()` 读回 `REGION_CTRL2`，确认 enable 生效后才打开访问。
  - 参考实现是 Rockchip 内核的 `pcie-dw-rockchip-acpi.c`。
- **按板选择访问器**：`pci_ecam.o` 从 arm64 的公共对象表移到 qemu_virt 的 `board.mk`，rk3588 的 `board.mk` 选 `pci_dwc.o`（链接期 Strategy）。
- **EL2 映射 DBI**：rk3588 的 `board.h` 定义 `BOARD_PCIE_DBI`（`0xa41000000`）和 `BOARD_PCIE_CFG`（`0xf4000000`）。
  `el2_mmu.c` 为 DBI 映射两个 2 MB 的 Device 块，L2 表池随之从 2 增到 3。只有定义了 DBI 的板这样做，qemu_virt 不变。

## 验证

| 项 | 结果 |
|---|---|
| host-test | 通过：`pci_dwc_test` 21 条断言。以下 6 个变异都会让测试失败（已确认）：<br>1. 去掉“链路未起”的检查；<br>2. 根总线放宽到所有 fn；<br>3. 目标总线写错；<br>4. fn 间隔写成 `<< 12`；<br>5. CTRL1 类型写错；<br>6. 不读回 enable。 |
| `make test` | 通过（`pause_confirmation` 故障注入轮按设计报 FAIL） |
| `make test-linux` | 通过（`Linux XVM PASS`） |
| x86 SVM / VMX | 都通过 |
| RK3588 构建 | 通过；`pci_dwc_start`、`pci_cfg_read` 和 3 张 L2 表都已链接进镜像 |
| 关卡② 独立审查 | PASS，风险 R3（改了 EL2 自己的页表，但只在 rk3588 上生效）。3 条 minor 和 3 条 nit 在合入前改完，见下 |

审查后的修改：
- 代码里加了“下游只认一级总线”的 `shortcut:` 注释；
- 补了 enable 写不进去时的测试；
- 读回循环改成规范的写法；
- spec 记下了切片 2 打开访问时要把配置窗口算进 `BOARD_HYP_MMIO`。

改完后重跑了 host-test 和 RK3588 构建，都通过。QEMU 和 x86 的门禁跑在改动之前的提交上；这些改动只涉及
`pci_dwc.c`（qemu_virt 和 x86 都不链接它）、测试和文档。

## 已知缺口

- `pci_dwc_start` 目前只有测试在调用，板上的调用方是切片 2 的链路拉起代码。在那之前，访问器在板上什么都不做。
- iATU 的行为和 EL2 对 DBI 的映射只经过读代码、host 测试和交叉编译，没有上板。上板验证在切片 2，
  要等用户同意给这块板断电、重启。
- 根端口 BAR 的大小探测写进 DBI 后会怎样，留到切片 2 上板确认。
