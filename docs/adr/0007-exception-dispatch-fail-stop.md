# Dispatch EL2 exceptions on ESR.EC and fail-stop (park) on anything unhandled

> **Status:** Accepted. **Milestone:** M3.1 (dispatch framework). HVC/PSCI sub-dispatch predates it (M1.5).

> 2026-12-24 补：ARM 上 MMIO 没能处理的 lower-EL Data Abort 和 Instruction Abort 不再一律 park。Stage-2 translation、permission、address size fault 改为向 guest 注入同步外部 abort，这正是下面「Consequences」第一条要求的“用真实处理（注入给 guest）替换 park”。仍然 park 的有：其他 fault 状态码（外部 abort、TLB conflict、access flag 等）、取指落在 guest 自己向量表里的指令 abort、SError、AArch32 入口和未知 EC（[报告](../reports/2026-12-24-arm-external-abort.md)）。

> 2026-12-28 补：EC 0x09（PACGA）、0x0A（LS64）、0x14（MRRS / MSRR / SYSP）、0x19（SVE）、0x1D（SME）、0x2D（GCSSTR）不再 park，改为向 guest 的 EL1 注入 UNDEF，不打印。它们是已知的异常类别，不是“未建模的退出”：对应特性不提供给 guest。其中 PACGA 没有 EL1 使能位，guest 的用户程序就能触发，park 等于让它停掉自己 VM 的 vCPU。表外的 EC 仍然 park（[spec](../superpowers/specs/2026-12-28-trap-fuzz.md)）。

When the guest traps to EL2, `el1_sync_handler` saves the guest frame and calls
`handle_exit(regs, esr)`. That function is the single decision point for every
synchronous exit, and it must answer two questions: which class of exit is this,
and what happens when the exit is one we do not (yet) handle? A learning
hypervisor that silently guesses at unrecognised exits hides bugs; one that
keeps running past a fault it could not service corrupts guest state invisibly.

**Decision:** Dispatch on `ESR_EL2.EC` (bits `[31:26]`):

- `EC = 0x16` (HVC from AArch64 EL1) → `handle_hvc`.
- `EC = 0x24` (Data Abort from a lower EL) → `mmio_handle_data_abort`
  ([[0006-mmio-trap-and-emulate-bus]]); on success the abort is consumed and we
  return to the guest.

Anything else — an unrecognised `EC`, **or** a Data Abort that the MMIO bus
declines (no matching region, or `ISV = 0`) — falls through to a **fail-stop**:
print a one-line diagnostic (`EC`, `ESR`, `ELR`) and enter an infinite `wfi`
loop. This is a deliberate park, not recovery. HVC is itself **two-level**:
`handle_hvc` first routes by SMCCC owner — function-ID byte `0x84` (32-bit) or
`0xC4` (64-bit) is **PSCI**, dispatched to `psci_handle` — and only otherwise
switches on the specific function ID, replying `SMCCC_NOT_SUPPORTED` for unknown
ones.

### `handle_exit` dispatch tree

```mermaid
flowchart TD
    E["Synchronous exit → el1_sync_handler<br/>handle_exit(regs, esr)"] --> EC{ESR.EC?}

    EC -->|"0x16 HVC"| HVC["handle_hvc"]
    EC -->|"0x24 Data Abort"| DA["mmio_handle_data_abort<br/>(ADR-0006)"]
    EC -->|"anything else"| PARK

    HVC --> OWN{SMCCC owner byte?}
    OWN -->|"0x84 / 0xC4 = PSCI"| PSCI["psci_handle"]
    OWN -->|"other function ID"| FID{known FID?}
    FID -->|yes| SERVE["service it"]
    FID -->|no| NS["return SMCCC_NOT_SUPPORTED<br/>(non-fatal, defined ABI)"]

    DA --> OK{emulated ok?}
    OK -->|yes| RES["advance ELR → resume guest"]
    OK -->|"no region / ISV=0"| PARK

    PARK["FAIL-STOP: print EC/ESR/ELR<br/>infinite wfi (deliberate park)"]

    classDef fatal fill:#fee,stroke:#c00;
    classDef ok fill:#e6ffe6,stroke:#0a0;
    class PARK fatal;
    class RES,SERVE,PSCI,NS ok;
```

## Considered Options

- **Fail-stop / park on unhandled exits (chosen)** — the safest default while the
  trap surface is still being built out: an unserviceable exit halts loudly with
  a diagnostic instead of returning to a guest in an undefined state. Easy to
  spot under QEMU and GDB; impossible to mistake for forward progress.
- **Inject the fault back into the guest (EL1 fault path)** — rejected for now:
  correct long-term behaviour for some aborts, but it requires synthesising
  guest exception state (ESR_EL1/FAR_EL1/vector entry) and presumes the guest can
  cope, which masks hypervisor bugs during bring-up.
- **Skip the instruction and continue** — rejected outright: advancing past an
  exit we did not understand is the worst option — silent guest corruption with
  no signal.

## Consequences

- **The park is a safety property, not a stub to be optimised away.** It is
  tempting to "fix" the infinite `wfi` into a `return`/continue to make a hang go
  away; doing so converts a loud, debuggable halt into silent guest corruption.
  Any change here must replace the park with a *real* handler (emulate, or inject
  to the guest), never with a bare continue.
- Unknown **HVC** function IDs are non-fatal — they return `SMCCC_NOT_SUPPORTED`
  per the SMCCC contract — whereas unknown **EC** classes are fatal (park). The
  asymmetry is intentional: an unknown hypercall is a defined ABI outcome; an
  unknown exit class is an unmodelled gap in the hypervisor.
- The HVC/PSCI two-level dispatch predates the M3.1 framework (it arrived with
  PSCI in M1.5); M3.1 generalised the top-level `handle_exit` to add the Data
  Abort/MMIO arm alongside it.
- The `0x24` arm advances `ELR_EL2` past the faulting load/store only on
  successful emulation; the data-abort handler owns that advance (see
  [[0006-mmio-trap-and-emulate-bus]]), so a declined abort never resumes the
  guest mid-instruction — it parks.
- Because there is a single global guest ([[0002-single-global-vm-single-vcpu]]),
  a park halts the whole system; with multiple VMs this policy would need to
  scope the halt to the offending VM rather than the machine.
