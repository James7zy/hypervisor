#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Integration test: boot the hypervisor with one or two bare-metal SVM guests
# in QEMU and check that every line of an expect file appears in the output
# (fixed-string match, order-independent). Optional SVM_FORBID names forbidden markers;
# SVM_EXPECT_EXIT=1 also requires QEMU to exit by itself (platform power-off);
# SVM_EXPECT_RE is one extended regex the output must match (a count's range);
# SVM_EXPECT_COUNT holds "N:regex" lines, each matched by exactly N lines;
# SVM_SHOW is an extended regex whose matching lines are printed (no check).
#
# Usage: sh tests/integration/run_svm_test.sh tests/svm/expect/<scenario>.txt
# Called by: make test-qemu / test-qemu-vtimer / test-qemu-dual
# Requires: SVM_BIN (and SVM_BIN2 for dual), HYPERVISOR_ELF set by Makefile,
#           qemu-system-aarch64 in PATH.
set -eu

EXPECT=${1:?usage: run_svm_test.sh <expect-file>}
: "${SVM_BIN:?must be set by make}"
[ -f "${EXPECT}" ] || { echo "ERROR: ${EXPECT} not found."; exit 1; }

TIMEOUT=${SVM_TEST_TIMEOUT:-10}

RC=0
OUTPUT=$(timeout "${TIMEOUT}" ./scripts/run-qemu.sh </dev/null 2>&1) || RC=$?

printf '%s\n' "${OUTPUT}" | sh tests/checks/check_svm_output.sh "${EXPECT}" "${SVM_FORBID:-}"
[ -z "${SVM_SHOW:-}" ] || printf '%s\n' "${OUTPUT}" | grep -E -- "${SVM_SHOW}" || true
if [ -n "${SVM_EXPECT_RE:-}" ]; then
    printf '%s\n' "${OUTPUT}" | grep -qE -- "${SVM_EXPECT_RE}" ||
        { echo "FAIL: no line matches /${SVM_EXPECT_RE}/"; exit 1; }
    echo "PASS: /${SVM_EXPECT_RE}/"
fi
# "N:regex" entries, one per line: exactly N output lines match regex.
if [ -n "${SVM_EXPECT_COUNT:-}" ]; then
    printf '%s\n' "${SVM_EXPECT_COUNT}" | while IFS= read -r want; do
        [ -n "${want}" ] || continue
        n=$(printf '%s\n' "${OUTPUT}" | grep -cE -- "${want#*:}" || true)
        [ "${n}" = "${want%%:*}" ] ||
            { echo "FAIL: ${n} lines match /${want#*:}/, want ${want%%:*}"; exit 1; }
        echo "PASS: ${n} lines match /${want#*:}/"
    done
fi
if [ "${SVM_EXPECT_EXIT:-0}" = 1 ]; then
    [ "${RC}" -ne 124 ] || { echo "FAIL: QEMU still running after ${TIMEOUT}s (no platform power-off)"; exit 1; }
    [ "${RC}" -eq 0 ] || { echo "FAIL: QEMU exited with rc=${RC}, not a power-off"; exit 1; }
    echo "PASS: QEMU exited by itself (rc=${RC})"
fi
