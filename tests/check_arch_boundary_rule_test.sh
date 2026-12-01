#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Regression test for check-arch-boundary.sh's isa-encoding and gic-terms
# rules: a synthetic non-arch file using an ISA encoding or a GIC/syndrome term
# must fail the scan, and a clean file must pass. Without this, a dead regex
# would ship with every gate green.
set -eu
cd "$(dirname "$0")/.."

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/hypervisor/common"

printf 'unsigned int leak = S2_ATTR_MASK;\n' > "$tmp/hypervisor/common/leak.c"
if CC= CPPFLAGS= ARCH_BOUNDARY_ROOT="$tmp/hypervisor" \
    sh scripts/check-arch-boundary.sh >/dev/null 2>&1; then
    echo "FAIL: isa-encoding rule missed S2_ATTR_MASK"
    exit 1
fi

# HV-043: GIC and syndrome vocabulary stays in arch/ (ADR-0032).
for leak in 'unsigned int x = ESR_EC_MASK;' 'unsigned int intid = 33;' \
            'struct spi_q *q;' 'unsigned int y = INTID_MAX;' 'u64 esr;' \
            'unsigned int z = HC_INTID_X;' 'unsigned int nr_spis;' \
            'void vm_arch_inject_spi(void);' 'unsigned int w = MAX_INTID;' \
            'u32 a = SMCCC_VERSION;' 'void smccc_call(void);'; do
    printf '%s\n' "$leak" > "$tmp/hypervisor/common/leak.c"
    if CC= CPPFLAGS= ARCH_BOUNDARY_ROOT="$tmp/hypervisor" \
        sh scripts/check-arch-boundary.sh >/dev/null 2>&1; then
        echo "FAIL: gic-terms rule missed: $leak"
        exit 1
    fi
done

printf 'unsigned int clean = 1;\n' > "$tmp/hypervisor/common/leak.c"
CC= CPPFLAGS= ARCH_BOUNDARY_ROOT="$tmp/hypervisor" \
    sh scripts/check-arch-boundary.sh >/dev/null

echo "check_arch_boundary_rule PASS"
