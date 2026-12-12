# Drive the platform from compile-time board constants, not a parsed FDT

> **Status:** Accepted. **Milestone:** M3.0. (Will be revisited at M4.)

QEMU passes the DTB physical address in `x0` at entry, exactly as a real boot
chain would on ARM. A general hypervisor discovers its platform — RAM size,
device base addresses, interrupt routing — by parsing that flattened device tree
(or ACPI) at runtime. But the milestones up to M3.4 target exactly one fixed
machine, QEMU `virt`, whose memory map and device addresses are known at build
time. A full FDT parser is real work (libfdt-equivalent, property lookup,
`#address-cells`/`#size-cells` handling) with no consumer that needs it yet.

**Decision:** Treat compile-time `BOARD_*` constants as the single source of
truth for the platform layout, and deliberately **discard the boot-time DTB
pointer**. `head.S` still forwards `x0` to `hypervisor_main(uintptr_t dtb_phys)`,
but `hypervisor/boot/main.c` drops it with `(void)dtb_phys;`. Everything the
hypervisor needs comes from `hypervisor/arch/arm64/board/qemu_virt/board.h`
(`BOARD_UART_BASE`, `BOARD_GIC_DIST_BASE`, `BOARD_GIC_RDIST_BASE`,
`BOARD_LINUX_RAM_IPA`/`_PA`/`_SIZE`, `BOARD_LINUX_IMAGE_PA`,
`BOARD_LINUX_DTB_IPA`/`_PA`, …) and the derived `struct vm_config` in
`hypervisor/common/vm/vm_config.h`.

Note this is the hypervisor's *own* config; the *guest* still gets a DTB
(`BOARD_LINUX_DTB_IPA`) that QEMU loads and the boot protocol points the guest at.

### The discarded DTB and the compile-time source of truth

```mermaid
flowchart TD
    QEMU["QEMU boot: DTB phys addr in x0"] --> HEAD["head.S forwards x0"]
    HEAD --> MAIN["hypervisor_main(uintptr_t dtb_phys)"]
    MAIN -->|"(void)dtb_phys;"| DROP["⊗ discarded<br/>(visible marker of the debt)"]

    BOARD["board.h — BOARD_* constants<br/>(single source of truth)"]
    BOARD --> CFG["struct vm_config (vm_config.h)"]
    BOARD --> S2["Stage-2 map (ADR-0004)"]
    BOARD --> DEV["passthrough/emulate split (ADR-0005)"]
    CFG --> SUB["UART / GIC / RAM windows / Image+DTB PAs"]

    MAIN --> BOARD

    GDTB["Guest still gets its own DTB<br/>(BOARD_LINUX_DTB_IPA, loaded by QEMU,<br/>pointed at via arm64 boot protocol)"]

    note["M4 (RK3588) supersedes this:<br/>real HW needs runtime DT/ACPI discovery<br/>→ will actually consume dtb_phys"]

    classDef debt fill:#fee,stroke:#c00;
    class DROP debt;
```

## Considered Options

- **Compile-time `BOARD_*` constants (chosen)** — zero runtime code, no parser to
  debug, and the entire platform map is one readable header. Cost: the binary is
  welded to one machine; changing the target means editing and rebuilding, and
  the genuine `x0` DTB is thrown away.
- **Parse the FDT at boot** — rejected for now: the production answer and what M4
  will need, but it is substantial infrastructure that buys nothing on a single
  fixed QEMU target. Building it now would be speculative generality.

## Consequences

- **This is acknowledged technical debt, not a finished design.** The discarded
  `dtb_phys` is the visible marker: a reader seeing `(void)dtb_phys;` should know
  runtime discovery was a conscious omission, not an oversight.
- The board constants encode QEMU `virt` specifics (PL011 at `0x0900_0000`, GIC
  at `0x0800_0000`/`0x080A_0000`, RAM windows). They are the same constants the
  device passthrough/emulation split in [[0005-device-passthrough-vs-emulation]]
  and the Stage-2 map in [[0004-stage2-static-1gb-block-mapping]] depend on, so a
  retarget touches all three.
- **M4 (RK3588) will supersede this.** Real hardware needs runtime DT (or ACPI)
  discovery: RAM size and device addresses are not knowable at build time across
  boards, and the boot firmware genuinely hands over a DTB to honour. When that
  lands it should introduce a superseding ADR and begin actually consuming
  `dtb_phys`.

## RK3588 之后的修订（2026-12-12）

上面「M4（RK3588）会取代本决定」没有发生：RK3588 移植仍用编译期常量，`board/rk3588/board.h` 与 `board/qemu_virt/board.h`
并列，按 defconfig 选板；`hypervisor_main` 仍丢弃 `dtb_phys`。核对目标架构差距表时
（[target-architecture.md](../reference/arm/target-architecture.md)）确认运行时 FDT 解析是唯一未实现的元素。

决定：继续不做。理由同原文——两块板各自一个板级目录，每个常量都能在构建时确定，没有任何代码需要运行时发现；
50 KB 客户镜像（`feature/small-image`）也不希望 EL2 多出一个解析器。

重新考虑的触发条件（任一满足）：

- 同一块板出现 RAM 大小或设备地址不同、又不值得各开一个板级目录的变体；
- 需要一个二进制跑多块板；
- 固件交来的 DTB 成了某个设备地址的唯一来源。

到那时另立 ADR 取代本条，`hypervisor_main` 开始使用 `dtb_phys`。
