#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Regression test for check-arch-boundary.sh's isa-encoding rule: a synthetic
# non-arch file using an ISA encoding must fail the scan, and a clean file must
# pass. Without this, a dead regex would ship with every gate green.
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

printf 'unsigned int clean = 1;\n' > "$tmp/hypervisor/common/leak.c"
CC= CPPFLAGS= ARCH_BOUNDARY_ROOT="$tmp/hypervisor" \
    sh scripts/check-arch-boundary.sh >/dev/null

echo "check_arch_boundary_rule PASS"
