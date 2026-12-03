#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# make bench oracle (XL-016): every named metric must have a line
#   PERF <name> n=<n> min=<t> median=<t> p99=<t> freq=<hz>
# with n >= 1000, 0 < min <= median <= p99 and freq > 0. No thresholds:
# TCG timing is for comparison, not pass/fail. Prints ticks and ns.
#
# Usage: sh tests/check_perf_output.sh <metric>... < qemu-output
set -eu
[ $# -gt 0 ] || { echo "usage: check_perf_output.sh <metric>... < output"; exit 1; }
tr -d '\r' | awk -v want="$*" '
BEGIN { n = split(want, names, " ") }
/PERF [a-z_]+ n=/ {
    sub(/.*PERF /, "PERF ")
    name = $2
    split("", v)
    for (i = 3; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] + 0 }
    ok = v["n"] >= 1000 && v["min"] > 0 && v["min"] <= v["median"] &&
         v["median"] <= v["p99"] && v["freq"] > 0
    if (!ok) { printf "FAIL: bad line: %s\n", $0; bad++; next }
    seen[name] = 1
    printf "PASS: %-6s n=%d min=%d median=%d p99=%d ticks | ns min=%.0f median=%.0f p99=%.0f (freq %d)\n",
        name, v["n"], v["min"], v["median"], v["p99"],
        v["min"] * 1e9 / v["freq"], v["median"] * 1e9 / v["freq"],
        v["p99"] * 1e9 / v["freq"], v["freq"]
}
END {
    for (i = 1; i <= n; i++)
        if (!(names[i] in seen)) { printf "FAIL: no PERF %s line\n", names[i]; bad++ }
    exit bad > 0
}'
