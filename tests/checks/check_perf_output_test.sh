#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
set -eu
GOOD='PERF hcall n=2000 min=40 median=50 p99=90 freq=62500000'
fails() {   # $1: what; stdin: output that must be rejected
    if sh tests/checks/check_perf_output.sh hcall > /dev/null; then
        echo "FAIL: $1 was accepted"; exit 1
    fi
}
printf '[vm1] %s\r\n' "${GOOD}" | sh tests/checks/check_perf_output.sh hcall > /dev/null
# Numbers compare as numbers ("9" < "10").
echo 'PERF hcall n=2000 min=9 median=10 p99=100 freq=62500000' |
    sh tests/checks/check_perf_output.sh hcall > /dev/null
printf '%s\n' "${GOOD}" | sed 's/hcall/mmio/' | fails 'a missing metric'
printf '%s\n' "${GOOD}" | sed 's/min=40/min=0/' | fails 'a zero min'
printf '%s\n' "${GOOD}" | sed 's/p99=90/p99=45/' | fails 'p99 below the median'
printf '%s\n' "${GOOD}" | sed 's/n=2000/n=999/' | fails 'too few samples'
printf '%s\n' "${GOOD}" | sed 's/ freq=62500000//' | fails 'no freq'
printf '%s\n%s\n' "${GOOD}" "$(printf '%s' "${GOOD}" | sed 's/median=50/median=30/')" |
    fails 'one bad line among good ones'
echo 'check_perf_output PASS (8 checks)'
