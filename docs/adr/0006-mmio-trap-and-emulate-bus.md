# Dispatch trapped MMIO through a fixed-size bus keyed on ISV-decoded accesses

> **Status:** Accepted. **Milestone:** M3.1.

Once devices are emulated rather than passed through (see
[[0005-device-passthrough-vs-emulation]]), a guest load/store to an emulated
device's IPA faults to EL2 as a Stage-2 data abort (ESR_EL2.EC = `0x24`). The
hypervisor must turn that raw abort into a structured `{which device, offset,
size, read/write, register}` access and route it to the right emulator — without
yet owning a guest instruction decoder. The two consumers (vGICv3 and the virtio
frame) are few and known at init time.

**Decision:** Provide a small MMIO bus in
`hypervisor/arch/arm64/vmexit/mmio.c`. Regions are held in a **fixed-size array**
(`MMIO_MAX_REGIONS = 8`) of `{base, len, handler, ctx}`; emulators self-register
with `mmio_bus_register(base, len, handler, ctx)` during init. On a Data Abort,
`mmio_handle_data_abort` decodes the access **entirely from ESR_EL2.ISS**, which
requires `ISS.ISV = 1` (Instruction Syndrome Valid). When `ISV = 0` the access is
reported unsupported (logged, returns `-1`) rather than fetched-and-decoded. A
linear scan matches the faulting IPA to a region; the handler is invoked with a
`struct mmio_access`, and on a read the result is written back to the guest's
destination GPR before ELR is advanced past the instruction.

> **Amended by [ADR-0029](0029-isv0-mmio-instruction-fetch.md) (HV-023a):**
> `ISV = 0` is no longer a fail-stop. The trap path now fetches the instruction
> at `ELR_EL2` with `AT S12E1R`, decodes it, and dispatches each element on this
> same bus; the `struct mmio_access` contract and every device handler are
> unchanged.

> **Amended 2026-12-02（XL-012，[H-210](https://linear.app/jamestam/issue/H-210)）：总线按 VM 区分。**
> 代码早已在 `hypervisor/common/io/mmio.c`（ADR-0015）。现在每个 VM 在 `struct vm.mmio` 里有自己的一条总线（每条
> 8 个区域），接口变为 `mmio_bus_register / dispatch / has(struct vm *, …)`（与 ACRN 的
> `register_mmio_emulation_handler(vm, …)` 同形）；数据中止路径用出错 vCPU 所属 VM 的总线，两个 VM 可以在同一地址
> 挂不同的设备。启动时为每个槽位注册一次（vGICv3 的 GICD / GICR、vuart），destroy / create 不清空：`create` 总是用
> 槽位自己的配置（ADR-0037），设备集合属于槽位。ponytail：`create` 接受别的配置（DM-004）时，在 create / destroy
> 里重建总线。io_req 的 `type` 按 ACRN 预留 `PORTIO = 0`、`PCICFG = 2`，没有实现（x86 的 PIO 总线随 AMD-Core）。

> **Amended 2026-12-02（HV-053 片 A，[H-255](https://linear.app/jamestam/issue/H-255)）：第二条总线：端口 I/O。**
> `struct vm.pio` 与 `vm.mmio` 同一个 `struct mmio_bus` 类型、同一张区域表，键是端口号；`common/io/mmio.c` 的
> 查找 / 分发改为以总线为参数，新增 `pio_bus_register / pio_bus_dispatch`，访问描述沿用 `struct mmio_access`
> （`addr` 即端口）。放在通用层而不是 `arch/x86/common`：注册者 `dm/vuart.c` 是通用代码，与 ACRN
> `register_pio_emulation_handler(vm, …)` 同形；ARM 构建也带这条空总线（8 个区域）。生命周期同 MMIO 总线：启动时
> 为每个槽位注册一次，destroy / create 不清空。只有 x86 的 IOIO 退出分发到它；没人认领的端口与处理函数失败一律
> 读全 1、写丢弃（ACRN `pio_default_read / write` 对 Service VM 与预启动 VM 的做法），转发给 DM 随 AMD-DM。

> **Amended 2026-12-02（HV-053 片 B，[H-255](https://linear.app/jamestam/issue/H-255)）：x86 的 MMIO 入口与越界。**
> x86 的 NPF（最终 GPA 不存在、不是取指）落在本 VM 的 MMIO 总线上时，由 `svm.c` 取指、解码（`arch/x86/common/instr_emul.c`，
> 移植 ACRN）后分发，与 arm64 的数据中止路径汇到同一个 `mmio_bus_dispatch`。x86 允许非对齐访问，一次访问可能越过区域末端：
> `bus_dispatch` 现在拒绝 `addr + size > base + len` 的访问（两条总线都适用；arm64 的访问天然对齐，不受影响），MMIO 上表现为
> 停 vCPU，PIO 上读全 1。从 RAM 跨进设备区的访问按 NPF 的 GPA 整宽分发，是已知限制。

### Data abort → structured access → emulator

```mermaid
sequenceDiagram
    autonumber
    participant G as Guest EL1
    participant V as el1_sync_handler
    participant M as mmio_handle_data_abort
    participant B as 出错 VM 的 MMIO bus<br/>(vm.mmio, [8])
    participant H as Device handler<br/>(vGIC / virtio)

    G->>V: load/store to emulated IPA<br/>(ESR.EC = 0x24 Data Abort)
    V->>M: handle_data_abort(regs, esr)
    alt ISS.ISV = 1
        M->>M: decode SAS(size), SRT(reg), WnR(dir) from ESR.ISS
        M->>M: IPA = (HPFAR[43:4]<<8) | (FAR[11:0])
        M->>B: linear scan: base ≤ IPA < base+len ?
        B->>H: handler(struct mmio_access)
        alt read
            H-->>M: value
            M->>G: write-back to GPR (SRT==31 → discard, XZR)
        else write
            Note over H: SRT==31 → source 0 (XZR)
        end
        M->>G: advance ELR past instruction → resume
    else ISV = 0 or no region
        M-->>V: return -1 (logged)
        V->>V: fail-stop / park (ADR-0007)
    end
```

## Considered Options

- **Fixed array + linear lookup (chosen)** — M3.x has at most a handful of
  regions (GICD, GICR, one or two virtio frames); a static `[8]` array with a
  linear scan needs no allocator, no locking, and no teardown path. `8` is ample
  headroom. Cost: a hard cap, and O(n) lookup — both irrelevant at this scale.
- **Dynamic / linked-list region registry** — rejected: real allocation
  machinery for a set that is fully known at init and never grows at runtime;
  pure overhead and a teardown burden with no current consumer.
- **Decode the faulting guest instruction (ISV=0 path)** — rejected for M3.x:
  Linux's GIC and virtio MMIO accesses are simple single-register loads/stores
  that the CPU reports with `ISV = 1`, handing us access size (`SAS`), transfer
  register (`SRT`), and direction (`WnR`) for free. Building a full AArch64
  load/store decoder to service `ISV = 0` would be substantial code for cases the
  guest does not generate here; we fail closed instead (see
  [[0007-exception-dispatch-fail-stop]]). **Superseded by
  [[0029-isv0-mmio-instruction-fetch]]** once HV-024 supplied the decoder.

## Consequences

- **The bus is the substrate emulated devices plug into.** vGICv3
  (`vgic_v3_mmio.c`) registers GICD and the cpu0 GICR; the virtio-console frame
  registers itself — all via `mmio_bus_register`. Adding an emulated device is a
  registration plus a handler, nothing more (the device-side decision is governed
  by [[0005-device-passthrough-vs-emulation]]).
- **Faulting IPA is reconstructed from FAR_EL2 + HPFAR_EL2**, not from the GPR
  contents: `HPFAR_EL2[43:4]` supplies IPA[47:12] (the 4 KB-aligned page), and
  `FAR_EL2[11:0]` supplies the page offset — `((hpfar & 0xFFFFFFFFFFF0) << 8) |
  (far & 0xFFF)`. This is the architectural way to get the *intermediate*
  physical address of a Stage-2 fault; FAR alone gives only the virtual address.
- **`ISV = 1` is a hard dependency**, not just an optimisation. A guest (or a
  future, less cooperative one) issuing an access the CPU reports with `ISV = 0`
  — e.g. certain load/store variants — will not be emulated; it is logged and
  the caller fail-stops. If such accesses ever appear, the ISV=0 branch must grow
  a real instruction decoder. *That decoder exists now; see
  [[0029-isv0-mmio-instruction-fetch]] for the replacement behaviour.*
- **Writes from / reads to the zero register are special-cased**: `SRT = 31`
  means XZR — a write sources `0`, and a read is discarded rather than clobbering
  a real GPR.
- The cap (`8`) is per VM since XL-012 (one bus per VM, see the amendment
  above); originally it was shared because there was a single bus, matching
  [[0002-single-global-vm-single-vcpu]].
