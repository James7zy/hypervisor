#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Which atomic instructions a linked arm64 image contains. An exclusive
# load/store loop has no bound: on the RK3588 one core that takes and frees
# a lock in a loop keeps another from its ticket for more than 300 ms. The
# whole image is read, so assembly files, inline asm and libgcc count too.
#
# usage: check_arm64_atomics.sh lse|llsc <elf>
#   lse:  the board's cores have LSE: LSE atomics, no exclusive, and no store
#         form (STADD...): Cortex-A76 erratum 1791580 breaks coherence there
#   llsc: they may lack it: exclusives, no LSE atomic (undefined there)
# OBJDUMP: the disassembler (default: objdump).
set -eu
want=$1 elf=$2
case $want in lse | llsc) ;; *) echo "usage: $0 lse|llsc <elf>" >&2; exit 2 ;; esac

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${OBJDUMP:-objdump}" -d --no-show-raw-insn "$elf" > "$tmp/dis"

# "<address>:\t<mnemonic>\t<operands>" under "<address> <symbol>:"
awk -F '\t' -v want="$want" -v elf="$elf" '
/^[0-9a-f]+ <.*>:$/ { sym = $0; sub(/^[^<]*</, "", sym); sub(/>:$/, "", sym); next }
/^ *[0-9a-f]+:\t/ {
    op = $2; sub(/ .*/, "", op)
    if (op !~ /^\./) insns++
    if (op ~ /^(lda?x|stl?x)(r[bh]?|p)$/) { ex++; exin[sym]++ }
    if (op ~ /^(ld|st)(add|clr|eor|set|[su]max|[su]min)(a|l|al)?[bh]?$/ ||
        op ~ /^swp(a|l|al)?[bh]?$/ || op ~ /^cas(a|l|al)?[bh]?$/ ||
        op ~ /^casp(a|l|al)?$/) { lse++; lsein[sym]++ }
    if (op ~ /^st(add|clr|eor|set|[su]max|[su]min)l?[bh]?$/) { st++; stin[sym]++ }
}
function where(t,   s) { for (s in t) printf "    %s: %d\n", s, t[s] }
END {
    if (!insns) { print "FAIL: " elf ": no code disassembled"; exit 1 }
    n = sprintf("%d exclusive, %d LSE of %d instructions", ex, lse, insns)
    if (want == "lse" && ex) { print "FAIL: " elf ": " n "; exclusives in:"; where(exin); exit 1 }
    if (want == "lse" && st) { print "FAIL: " elf ": " n "; " st " store atomics in:"; where(stin); exit 1 }
    if (want == "llsc" && lse) { print "FAIL: " elf ": " n "; LSE in:"; where(lsein); exit 1 }
    if (!(want == "lse" ? lse : ex)) { print "FAIL: " elf ": " n "; no " want " atomic found"; exit 1 }
    print "PASS: " elf " (" want "): " n
}' "$tmp/dis"
