# hypervisor

A research Type-1 hypervisor inspired by ACRN (directory layout mirrors ACRN's
`hypervisor/`), Xvisor and bao. ARM64 (AArch64) comes first, AMD SVM second
and Intel VT-x last (ADR-0032).

| Architecture | Status |
|---|---|
| ARM64 (QEMU `virt`) | **runs** a Service VM, a static Linux VM and a DM-launched VM2; `make test`, `make test-linux` |
| ARM64 (RK3588) | planned (real-hardware bring-up) |
| x86-64 AMD SVM (QEMU TCG) | **runs** two Linux VMs, a Service VM with DM-launched VM2 (virtio-pci) and PCI passthrough behind AMD-Vi; `make test-x86`, `make test-x86-linux`, `make test-x86-dm` |
| x86-64 Intel VT-x (QEMU + nested KVM) | **runs** the same as AMD, PCI passthrough behind VT-d; `X86=vmx` on `make test-x86`, `make test-x86-linux`, `make test-x86-dm` |

## Status

On QEMU `virt`, Linux guests run side by side: per-VM Stage-2 page table,
VMID, vGICv3 and vuart, a scheduler with 10 ms time slices on shared pCPUs,
and runtime VM create / reset / destroy. VM0 is the Service VM: its kernel
module (HSM, `guest/hsm/`) hands forwarded MMIO to the user-space Device Model
(`devicemodel/`, `hyper-dm`), which launches VM2 and gives it virtio
console, block and net. EL2 owns the physical PL011; `Ctrl-T` opens an EL2
shell to switch console focus between the vuarts.

`hypervisor/dm/` is EL2 code (console arbitration, vuart, EL2 shell), named
after ACRN's `hypervisor/dm/`; the user-space Device Model is `devicemodel/`.

The generic code reaches the architecture only through `*_arch_*` hooks and
`<arch/...>` headers, enforced by `make test`, which also builds the x86
hypervisor on every run.

The roadmap and its execution tracking live only in Jira
(project [`HV`](https://hackers7corsair.atlassian.net/jira/software/projects/HV); moved there on 2026-12-09, Linear and GitHub retired).
`M0`–`M16` in this repo are
historical names, not the plan. Ordering rationale behind them:
[ADR-0016](docs/adr/0016-acrn-model-roadmap-decisions.md),
[ADR-0017](docs/adr/0017-el2-hardening-before-scheduler-and-passthrough-milestone.md).

> Historical specs and ADRs use old milestone numbers (renumbered 2026-08-10) —
> e.g. a spec filename says `m5` for what is now M10.

## Quickstart

```sh
export ARCH=arm64                               # default; ARCH=x86 selects the x86 build
export CROSS_COMPILE=aarch64-none-linux-gnu-    # the compiler must be on PATH
make qemu_virt_defconfig   # copy arch/arm64/configs/qemu_virt_defconfig → .config
make                    # build build/hypervisor.elf + build/hypervisor.bin
LINUX_IMAGE=/path/to/Image LINUX_INITRD=/path/to/initramfs.cpio.gz make run
```

You should see `[hv] Hello from EL2 on qemu_virt, CurrentEL=0x8` within ~3 s.
With an initramfs configured, both VMs boot to a busybox shell (`vm0:~ #` /
`vm1:~ #`). Exit QEMU with `Ctrl-A x`.

`make help` lists the boards of the current `ARCH`; `scripts/build.sh -h` wraps
all of this; `make test-x86-stub` builds x86 without touching `.config`, and
`make test-x86` boots it on QEMU (TCG with SVM + NPT).

Constraints that are easy to trip over:

- **`-m 4G` is required** (already set in `scripts/run-qemu.sh`): VM0's RAM is
  backed at PA `0x80000000`, VM1's at `0xC0000000`.
- **The kernel `Image` must fit ~31 MB** — a full `defconfig` Image overruns
  the DTB. Use the known-good trimmed config
  `guest/arm64/linux-6.12-qemu_virt.config` (`olddefconfig`) before building.
- **Use `make run` / `make test`, not the QEMU script directly** — `board.mk`
  feeds both `CONFIG_NR_CPUS` and QEMU's `-smp`.

### EL2 shell

Both guests share one physical UART, so EL2 mediates console input:

```
Ctrl-T            # drop into the hypervisor shell (again to return)
hv> vm_list       # VMs, their pCPUs, state, and current console focus
hv> vm_console 1  # attach console input to VM 1
```

Guest output is unaffected by focus — only input is routed.

GDB attach:

```sh
LINUX_IMAGE=/path/to/Image QEMU_EXTRA_ARGS="-s -S" make run
aarch64-none-linux-gnu-gdb build/hypervisor.elf -ex 'target remote :1234'
```

## Requirements

- `aarch64-none-linux-gnu-gcc` >= 10 and binutils
- `x86_64-linux-gnu-gcc`, `qemu-system-aarch64` >= 6.0, `qemu-system-x86_64` (x86 gates), `dtc`
- Host `cc` (offset checks) and `perl` (arch-boundary check in `make test`)

## Verification

No CI; verification is local.

1. `make host-test` — pure-logic tests compiled with the host `cc`, seconds.
2. `make test` — 4 static checks (arch boundary, x86 build, offsets) and 31
   ARM QEMU scenarios with bare-metal test guests (`tests/svm/`, `tests/arm64/vspi/`);
   minutes (ADR-0009).
3. `make test-linux` — real Linux gate: Service VM, VM1 and DM-launched VM2
   to a shell, VM1 reboot; needs the out-of-tree images (sha256 checked).
4. x86: `make test-x86` (test guests, passthrough), `make test-x86-linux`,
   `make test-x86-dm`.
5. `make` must build with zero warnings (`-Werror` is on).
6. `make bench` — ARM performance baseline (hypercall, MMIO, vIRQ, io_req,
   vCPU switch in CNTVCT ticks); not part of `make test`, it fails only if a
   metric is missing or malformed. Re-run at the end of each batch and compare
   with docs/reports/2026-12-03-xl016-perf-baseline.md.
7. `make test-soak` — the three Linux VMs under load for `SOAK_SECONDS` (default
   1800) with VM2's disk and hwrng I/O through the DM; no panic, stall or lost
   progress allowed; not part of `make test`. Logs in build/soak/.

## Documentation

- [Docs index](docs/README.md)
- [Current architecture](docs/reference/arm/current-architecture.md) — modules, objects, sequences
- [Target ACRN architecture](docs/reference/arm/target-architecture.md) — not yet implemented
- Design specs `docs/superpowers/specs/` · decisions `docs/adr/` ·
  references `docs/reference/` (arm = implementation baseline, x86 = VT-x
  contrast) · debug walkthroughs `docs/debug/`
- Project guidance for contributors and agents: [`CLAUDE.md`](CLAUDE.md)

## License

See [`LICENSE`](LICENSE).
