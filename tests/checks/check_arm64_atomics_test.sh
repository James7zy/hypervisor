#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# check_arm64_atomics.sh must know every exclusive and LSE mnemonic, and must
# fail on an image with no code; the listings are made up.
set -eu
cd "$(dirname "$0")/../.."

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
printf '#!/bin/sh\ncat "$3"\n' > "$tmp/objdump"        # -d --no-show-raw-insn <file>
chmod +x "$tmp/objdump"

# expect 0|1 <mode> <text the output must have> <mnemonics...>
expect() {
    rc=$1 mode=$2 text=$3
    shift 3
    printf '\nx:     file format elf64-littleaarch64\n\n0000000040080000 <f>:\n' > "$tmp/x"
    for op in "$@"; do printf '    40080000:\t%s\tw0, [x1]\n' "$op"; done >> "$tmp/x"
    got=0
    OBJDUMP="$tmp/objdump" sh tests/checks/check_arm64_atomics.sh "$mode" "$tmp/x" > "$tmp/out" 2>&1 || got=1
    [ $got = "$rc" ] && grep -q "$text" "$tmp/out" || {
        echo "FAIL: $mode, '$*': exit $got, want $rc and '$text'"; cat "$tmp/out"; exit 1; }
}

for op in ldxr ldxrb ldxrh ldxp ldaxr ldaxrb ldaxrh ldaxp \
          stxr stxrb stxrh stxp stlxr stlxrb stlxrh stlxp; do
    expect 1 lse 'exclusives in' ldadd "$op"
    expect 0 llsc PASS "$op"
done
for op in ldadd ldadda ldaddal ldaddlb ldclrh ldeor ldsetal ldsmax ldumin \
          swp swpal swpab cas casal caslh casp caspal; do
    expect 1 llsc 'LSE in' ldxr "$op"
    expect 0 lse PASS "$op"
done
# the store forms: LSE, and refused where LSE is allowed
for st in stadd stclr steor stset stsmax stsmin stumax stumin; do
    for suf in '' b h l lb lh; do
        expect 1 llsc 'LSE in' ldxr $st$suf
        expect 1 lse 'store atomics in' ldadd $st$suf
    done
done
expect 0 lse PASS ldadd str strb strh stp stnp stur sturb sttr stlr stlrb stlrh stlur
# neither: plain, acquire/release and unprivileged accesses
for mode in lse llsc; do
    expect 1 $mode "no $mode atomic" ldar ldarb stlr ldapr ldr str ldp stp ldtr sttr clrex csel
    expect 1 $mode 'no code' .word
    expect 1 $mode 'no code'
done
echo "check_arm64_atomics PASS"
