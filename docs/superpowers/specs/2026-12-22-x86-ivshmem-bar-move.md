# x86：ivshmem BAR2 迁移后，新位置是双向共享内存

状态：完成（结果见文末）。Jira：HV-6（Device Model 与 HSM）。

## 背景

- ARM 的 test-linux 里，VM2 背着内核把 ivshmem BAR2 改写到 0x20000000（只写一个 4 字节的低 dword），并检查三件事：
  - 旧位置读到全 1，即 DM miss；
  - 新位置能读到 HYPE；
  - 在新位置 +0x200 写入 0x600df00d，Service VM 从 `/dev/shm/hyper-shm` 读到同一个值。
  
  之后把 BAR2 移回，再读回这个值。
- x86 的 test-x86-linux 只覆盖了一部分：BAR2 改到 0xf0000000 后，只检查旧位置读到全 1、移回后读到 HYPE。
  **新位置是否真的映射了共享内存，没有检查**，因为 x86 guest 没有任意物理地址的 peek 工具（ARM 用的是 `mmio_peek.ko`）。
  0xf0000000 是否在 VM2 的 PCI 窗口里，也没有核对过。
- DM 的 ivshmem 会跟随 BAR 迁移：`pci_core` 的 BAR 更新先 unmap，再 SET_MEMSEG 到新地址。x86 上要靠 HSM 的 MAP 和 hypervisor 的 EPT/NPT 来完成。
  如果新位置没有映射，或者旧位置没有解除映射，现有测试都发现不了。

## 设计

1. **测试**：在 test-x86-linux 的 ivshmem 步骤里补齐 ARM 的断言：
   - 新位置读到 HYPE；
   - 在新位置写入，Service VM 能读到；
   - 移回后 guest 读到这个值。
   
   新位置要放在 VM2 的 PCI 窗口里，与其他 BAR 不冲突。由 RED 核对 `_CRS` 和窗口，如果 0xf0000000 不在窗口内就换一个地址。
2. **x86 guest 访问任意物理地址**：先找已有的办法。比如 `/dev/mem`（要看 x86 gate 内核的 `CONFIG_DEVMEM` / `STRICT_DEVMEM`），或者 `resource_peek` 是否能映射任意物理地址。
   只有确实没有办法时，才把 `guest/mmio_peek` 编进 x86 内核树的 initramfs，并按换镜像流程处理。由 RED 评估后选一种。
3. **develop 可能本来就是对的**：那这一片只补测试。如果 RED 发现新位置没有映射，或者旧位置没有解除映射，GREEN 修 DM、HSM 或 hypervisor。
4. **不做**：
   - BAR 的 64 位高 dword 迁移，也就是迁到 4 GiB 以上，ARM 也没测；
   - 多 peer；
   - virtio-pci 的 BAR 迁移。

## 设计模式

- 复用：直接用现有的 BAR 跟随机制，也就是 `pci_core` 的 BAR 更新回调和 ivshmem 的 map/unmap，不引入新结构。

## 验证

- **RED**：一个测试提交，要能杀掉两个变异体：
  - DM 在 BAR 迁移时不重新映射；
  - DM 只 map 新位置，不 unmap 旧位置。
  
  如果 develop 本来就对，就按只补测试的切片处理。
- **关卡②**：只补测试时，跑精简版：受影响的目标在每个架构上各跑 2 次，加上 host-test 和 self-test。有 feat 时跑常规 8 项。

## RED 修正（2026-12-22）

- **只补测试**：develop 上 svm 和 vmx 都已通过扩展后的步骤。测试提交是 4fc98a07，不换镜像。
- **访问方法**：用 busybox `devmem`（走 `/dev/mem`）。
  - gate 内核是 `DEVMEM=y`、`STRICT_DEVMEM=y`，没开 `IO_STRICT_DEVMEM`。x86 的 `devmem_is_allowed` 放行既不是 RAM 也没被独占占用的页。
  - 外层和内层 initramfs 里的 busybox 都带 devmem applet。
  - `resource_peek` 不能用：它按 fstat 的大小来 mmap，而 `/dev/mem` 的大小是 0。
  - 不需要 mmio_peek。
- **新地址**：沿用 0xf0000000。
  - 它在 `GUEST_PCI_MMIO` 0xC0000000 到 0xFEC00000 之间，也就是 PCI0 的 `_CRS` 窗口内。
  - gate 现在会断言它在窗口里，并且不和任何 BAR 重叠。
- **变异体**（DM 中 `ivshmem.c` 的改动），都被杀掉：
  - `noremap`：BAR 迁移时不调用 `bar2_sync`。在 svm 上，被旧、新两侧的断言一起杀掉。
  - `nounmap`：只 map 不 unmap。在 svm 上，被旧位置的断言杀掉。
  - `newplace`：只 unmap 不在新位置 map。在 svm 和 vmx 上，只有新增的断言能杀掉它。
- **路径**：
  1. CF8/CFC 写入变成 io_req，交给 DM 的 BAR 更新，再到 `ivshmem_baraddr` → `bar2_sync`。
  2. `bar2_sync` 先 `vm_pause_quiesced`，然后 UNSET_MEMSEG，再 SET_MEMSEG，最后 `vm_resume`。
  3. hypervisor 的 `mem_region_locked` 要求 VM 已暂停并静默，否则返回 EBUSY。
  4. svm 上，改完 NPT 后给每个 vCPU 设置 `VMCB_TLB_CONTROL`。vmx 上用的是 `ept_stale`，下次进入 guest 前先做 INVEPT。
- **已知缺口：漏掉 TLB/EPT flush 在 QEMU 上抓不到**，所以没写 flush 变异体。
  - TCG 下，每个检查都是新进程，guest 换 CR3 时 QEMU 就会刷 softmmu TLB。
  - nested KVM 下，L1 修改 EPT 时，L0 会丢掉它的影子副本。

## 结果

- **提交**：只有 test `4fc98a07`（12-22 06:47），只改 `tests/run_x86_linux_test.py`（+24/−4）。没有 feat：develop 本来就是对的。
- **日志**：`hv-artifacts/rk3588-gates/xbarmove/`（`red/`、`gate/`）。
- **RED**（`red/`）：
    - develop 上 svm 与 vmx 都通过扩展后的步骤（`red-svm.log`、`red-vmx.log`）。访问方法用 busybox `devmem`，不换镜像，见“RED 修正”。
    - 新地址仍是 0xf0000000。gate 现在断言它在 0xc0000000–0xfebfffff 之内，并且和 sysfs `resource` 里列出的其他 BAR 都不重叠。
    - **变异**：断言比较的是元组 `(gone, at, took, back)`，期望值是 `(["0xffffffff"], [0x45505948], ["600df00d"], ["0x45505948", "0x600df00d"])`。四项分别是：旧位置的读、新位置的读、Service VM 读到的值、移回后的两次读。

| 变异 | 后端 | 实际值 | 失败的元素 |
|---|---|---|---|
| `noremap`（BAR 更新不调 `bar2_sync`） | svm | `(['0x45505948'], ['0xFFFFFFFF'], ['00000000'], ['0x45505948', '0x0'])` | 旧位置仍是 HYPE；新位置全 1；Service VM 读到 0；移回后 +0x200 是 0 |
| `nounmap`（只 map 不 unmap） | svm | `(['0x45505948'], ['0x45505948'], ['600df00d'], ['0x45505948', '0x600df00d'])` | 只有旧位置那一项 |
| `newplace`（只在第一次的地址上 map） | svm、vmx | `(['0xffffffff'], ['0xFFFFFFFF'], ['00000000'], ['0x45505948', '0x0'])` | 新位置、Service VM、+0x200 三项；旧断言检查的两项（旧位置全 1、移回后 HYPE）都通过，所以只有新增的断言能杀掉它 |

- **审查**：PASS，没有发现问题。以下据协调者转述：
    - **顺序**：pause-quiesce → UNMAP → MAP → resume。VM 没暂停时，hypervisor 返回 EBUSY。svm 的 `TLB_CONTROL` 和 vmx 的 `ept_stale` → INVEPT 都在任何 vCPU 再次运行之前生效，所以不存在读到旧映射的时间窗。
    - 中途失败时，两个映射都不留，不会出现两个都在的情况。
    - 迁到 LAPIC、IOAPIC 上，或者迁出窗口，都会被拒绝。迁到 VM 自己的 RAM 或 BAR 上只会伤到 guest 自己，这和 ACRN、arm64 一样。
    - `devmem` 用 O_SYNC 打开，所以这页是 UC-minus，和 sysfs 的映射一样。O_SYNC 这一点审查方凭记忆给出，没有对照 busybox 源码核对。
    - 留在 +0x200 的那个字不影响后面的任何步骤。
- **门禁**（`4fc98a07`，`gate/sum`）：5/5 rc=0。按 `pins.log`，vmx #1 和 svm #1 在 07:02:09 并行；svm #2（07:08:15）和 vmx #2（07:13:52）各自单独跑。

```
head 4fc98a07 make X86=vmx test-x86-linux rc=0 time=202s [on-D-s0]
head 4fc98a07 make test-x86-linux rc=0 time=346s [on-D-s1]
head 4fc98a07 make test-x86-linux rc=0 time=337s [on-D-s0]
head 4fc98a07 make X86=vmx test-x86-linux rc=0 time=243s [on-D-s0]
head 4fc98a07 make host-test rc=0 time=42s [local]
```

  - **BAR2 那一行**：4 次运行中，BAR2 迁移那一段逐字相同：

    ```
    BAR2 moved 0xc0100000 -> 0xf0000000: its old place read all ones, the new one HYPE and took a write the Service VM read; back: HYPE and the write again
    ```

    同一行前半段的 hsm-upcalls 计数每次不同：BAR2 是 +0 或 +2，BAR0 是 +64 或 +66。上一片 xdmmsix 的门禁里也是这样。
  - **fault**：没有 IOMMU、IRTE 或 DMA 拦截的行。内核栈回溯里的 `handle_mm_fault` 不算，前几片也有。
  - **stdout**：和 xdmmsix 门禁的同一份 xlin 运行对比（数字归一化之后），4 次都只有 BAR2 那一行不同。
  - **svm 单独那次的 rng**：svm #2 的 rng 是 `ioeventfd 1996`，回到了 xvsock 的水平（xvsock 两次 svm 是 1995 和 2059）。所以 xdmmsix 单独那次的 1676 是运行之间的波动。svm #1 是 1803（与 vmx #1 并行）。
  - 两个 parser 的自检 PASS，`host.log` 97 条 PASS、0 条 FAIL，`commit-msg.log` rc=0。
- **沿用的门禁**（只补测试，按精简门禁）：
    - 相对 GREEN 门禁跑的 `fd5a6a46`，测试以外唯一的差异是 `guest/ivshmem_msix/ivshmem_msix.c` 的头部注释。
    - pin 的 initramfs 没有变（`tests/x86-linux-gate.sha256` 相对 `fd5a6a46` 没有改动）。
    - x86 的 hypervisor 桩 sha 与 xdmmsix 的相同（svm `20745cd3…`、vmx `31aa2529…`、vmxpf `5d8930ec…`）。
    - 所以 `make test`、`test-linux`、rk3588 构建、`test-x86`、`test-x86-dm` 沿用 xdmmsix 的门禁（`fd5a6a46`，12/12 rc=0）。
- **已知缺口**：
    - 漏掉 TLB/EPT flush 在 QEMU 上抓不到：TCG 下每次换 CR3 都会刷 softmmu TLB；nested KVM 下 L1 修改 EPT 时，L0 会丢掉影子副本。
    - 迁到 4 GiB 以上（改写高 dword）没有覆盖。
    - 真实硬件上 UC 和 WB 两种别名同时存在的问题，QEMU 上看不出来。
