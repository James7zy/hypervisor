# XL-003/ARM：设备窗口按 VM 授权（Stage-2）

> **Status:** 设计（关卡①，架构师已批准）。日期 2026-12-01。归属
> [H-220](https://linear.app/jamestam/issue/H-220)（父票 XL-003 / H-124）。批次
> HV-Isolation-MultiArch（时间盒至 2026-12-21）。阻塞 HV-027/ARM（H-233）。

## 问题

`stage2_build()` 把 IPA 0–1 GiB 设备区整段恒等映射给**每个** VM，只挖掉 GIC 与 PL011 两个
2 MB 窗口（它们走陷入模拟）。于是任一 VM 都能直接访问 virtio-mmio、PCIe、RTC、GPIO 等
所有物理设备，包括别的 VM 正在用的设备。

现状核对：Linux DTB（`guest/qemu_virt.dts`）只描述 GIC、PL011、timer、PSCI；SVM fixture
只访问 GIC/PL011（陷入）和 0x09010000（MMIO 转发，未映射）。**今天没有任何 VM 需要恒等
映射的设备区**。

## 设计

- `struct vm_config` 增加 `dev_win[VM_MAX_DEV_WIN]`（`base`、`size`，`size = 0` 表示空位）。
  `VM_MAX_DEV_WIN = 2`：够 HV-027/ARM 的第一个直通设备，再多时改为指针 + 计数。
- `stage2_build()` 不再映射整段设备区，只把每个授权窗口以 Device-nGnRE、RW、XN 恒等映射。
- 窗口校验（`dev_config_valid`，build 与 self-check 共用）：4 KB 对齐、不回绕、整体落在
  设备区 `[0, 1 GiB)` 内、不碰 GIC 与 PL011 的 2 MB 陷入窗口、同一 VM 的窗口互不重叠。不合法则
  `S2_EINVAL`，不装任何映射。编译期断言保证所有 GICR 帧都在 GIC 的 2 MB 陷入窗口内，否则窗口
  可能映射到真实 GICR（RK3588 或 CPU 数变多时会触发）。
- **MEM_REGION 源区间限定在调用者配置的 RAM 内**（关卡②评审打回项，HV-039 spec 把它留给
  本片）：调用者 Stage-2 里的设备窗口和 EL2 的 io_req 页都不属于它，不能以 Normal WB 转给
  别的 VM。这条检查取代 HV-039 的 io_req 特判。
- `stage2_build_check()` 改为：设备区里的每个叶子必须整体落在某个授权窗口内、OA 恒等、属性为
  Device；设备字节数等于窗口大小之和。
- 未授权访问：Service VM 自己 → 无 MMIO 区 → park 当前 vCPU（既有 `s2 fault` 路径）；
  用户 VM → 按 HV-023b 转发给 Service VM 的 DM（ACRN 语义）。两种情况都到不了设备。
- 配置：只有 `CONFIG_SVM_XVM2` profile（s2bounds/s2fault 用）授权窗口：VM0 得到 QEMU virt
  virtio-mmio 第一页 `0x0a000000`，VM1 得到第二页 `0x0a001000`。Linux profile 与其余 SVM
  profile 都没有窗口。
- 选用模式：配置表驱动（既有 `vm_configs[]` 静态表），不新增抽象；放弃“设备授权表 + 运行时
  查询”的注册表形态（今天没有动态授权的消费者，HV-045 动态 VM 时再评估）。

```mermaid
flowchart LR
    C["vm_configs[i].dev_win[]"] --> V{"dev_config_valid"}
    V -- 否 --> E["S2_EINVAL，不装映射"]
    V -- 是 --> B["stage2_build：RAM + 授权窗口"]
    B --> K["stage2_build_check：叶子 ⊆ 窗口"]
```

## 不做

- 跨 VM 的窗口独占：配置是静态、受信任的，代码不校验两个 VM 的窗口是否重叠；动态授权
  （HV-045）出现时在授权入口校验。
- 配置拆分成通用核心 + `vm_config_arch`（XL-003/通用）。
- 设备直通的中断与 DMA（HV-027 / HV-028）。
- 向 guest 注入同步 abort（替代 park）：现有 park 足够隔离，注入 abort 需要 guest 异常向量
  语义，留到第一个需要“访问失败可恢复”的 guest。

## 验收

- host-test（`stage2_build_test`）：默认 profile 设备区没有任何叶子；带窗口的配置只映射窗口
  （窗口外 4 KB 未映射）；非法窗口（未对齐、半页、越过 1 GiB、回绕、碰 GIC/PL011 窗口、互相
  重叠）被拒且不装映射；self-check 拒绝窗口外的设备叶子。`hypercall_test`：MEM_REGION 源在
  设备窗口或越过调用者 RAM 末尾 → `HC_EINVAL`，arch 未被调用。
- QEMU：`test-qemu-s2bounds` 新增 probe 3：VM0 先读自己窗口里的 virtio-mmio magic
  （`0x74726976`，证明授权映射可用），再读 VM1 独占的窗口 → `[hv] s2 fault` park，VM1 继续跑完。
  （票面写“VM1 访问 VM0 独占窗口”；s2bounds 的探针固定是 VM0、幸存者是 VM1，角色镜像，
  语义相同。）
- `make test`、`make test-linux` 全绿。
- **可能的假阳性**：如果授权映射本身坏了，“读别人窗口 fault”也会成立。所以 probe 3 先在
  自己的窗口读到 magic；同时旧实现下 probe 3 会读到第二页的 magic 而打印 SURVIVED（禁止标记）。
