#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Arch boundary check (ADR-0015; migration: docs/superpowers/specs/2026-09-29-arch-boundary-design.md).
#
# Code outside hypervisor/arch/ must reach the architecture only through
# *_arch_* hooks and <arch/xxx.h> headers (ADR-0015). This scans every
# non-arch source file for forbidden patterns and fails on any hit. Comments
# and string literals are blanked first, so prose and log text such as
# "[hv] PSCI: ..." do not count; #include paths are kept and checked.
#
# It also checks the x86 vendor seam: arch/x86/common must not reach into a
# virtualization backend (svm/, vmx/) except through common/vendor.h.
#
# The exceptions are in exempt() below: permanent ones, and gic-terms ones
# that each name the ticket removing them.
#
# With CC and CPPFLAGS set (make check-arch-boundary does this), it also
# preprocesses every non-arch .c file and fails if it pulls in, even
# transitively, an arch header other than the public <arch/xxx.h> ones --
# grep alone cannot see a board.h reached through another header.
#
# Needs: sh, perl, grep, sed, sort, comm (and CC for the transitive pass).
# Usage: sh scripts/check-arch-boundary.sh    (from any directory)
set -eu
cd "$(dirname "$0")/.."

ROOT=${ARCH_BOUNDARY_ROOT:-hypervisor}

# rule-id  extended-regex (matched against comment-stripped source)
RULES='
asm        (^|[^A-Za-z0-9_])(__asm__|asm)([^A-Za-z0-9_]|$)
sysreg     [A-Za-z0-9]_(EL[0-3]|el[0-3])([^A-Za-z0-9_]|$)|(^|[^A-Za-z0-9_])(ICH|ICC)_[A-Z0-9_]+
psci       (^|[^A-Za-z0-9_])(psci|PSCI)
vgic       (^|[^A-Za-z0-9_])vgic
stage2     (^|[^A-Za-z0-9_])stage2
gic        (^|[^A-Za-z0-9_])gic_
vtimer     (^|[^A-Za-z0-9_])vtimer
board      (^|[^A-Za-z0-9_])BOARD_[A-Z0-9_]+|board\.h
arch-path  #[[:space:]]*include[[:space:]]*[<"].*arch/(arm64|x86|riscv)/
isa-encoding (^|[^A-Za-z0-9_])(S2_ATTR_|S2_PROT_|S2_XN|s2_table|s2_(map|unmap|protect|pool)|insn_decode)
gic-terms  (^|[^A-Za-z0-9])(ESR|esr|INTID|intid|SPI|spi|SMCCC|smccc)(_|s?[^A-Za-z0-9_]|s?$)
'

# Permanent exemptions: the static VM configuration table IS board config
# (ADR-0008), so it may read BOARD_* constants.
# Temporary gic-terms exemptions must each name the ticket that removes them;
# XL-010 removed the last ones (ADR-0034). Do not add one without a ticket. A
# future SPI *bus* driver outside arch/ would trip this rule too: exempt it
# here then.
exempt() {
    case "$1 $2" in
        "$ROOT/common/vm/vm_configs.c board") return 0 ;;
    esac
    return 1
}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

found=$tmp/found
: > "$found"
status=0

# record FILE RULE: note a violation; its report lines are read from stdin.
record() {
    echo "$1 $2" >> "$found"
    cat > "$(report_file "$1" "$2")"
}

report_file() {
    echo "$tmp/$(echo "$1 $2" | tr '/ ' '__')"
}

files=$(find "$ROOT" -path "$ROOT/arch" -prune -o -type f \
        \( -name '*.c' -o -name '*.h' -o -name '*.S' \) -print | sort)

for f in $files; do
    case "$f" in
        *.S)
            printf '%s: asm-file: assembly source outside arch/\n' "$f" \
                | record "$f" asm-file
            continue ;;
    esac
    # Blank string literals and comments, keeping every newline so the
    # reported line numbers are the real ones. #include paths are kept
    # verbatim: a quoted path is code, not prose.
    perl -0777 -pe '
        s{(^[ \t]*\#[ \t]*include[ \t]*[<"][^>"\n]*[>"])|("(?:\\.|[^"\\\n])*")|(\x27(?:\\.|[^\x27\\\n])*\x27)|(/\*.*?\*/)|(//[^\n]*)}{
            defined $1 ? $1 : defined $2 ? q("") : defined $3 ? $3 :
            do { (my $c = $4 // q()) =~ s/[^\n]//g; $c }
        }gsme' "$f" > "$tmp/src"
    printf '%s\n' "$RULES" | while read -r id re; do
        [ -n "$id" ] || continue
        exempt "$f" "$id" && continue
        rc=0
        grep -En -- "$re" "$tmp/src" > "$tmp/hits" || rc=$?
        if [ "$rc" -eq 0 ]; then
            sed "s#^#$f: $id: #" "$tmp/hits" | record "$f" "$id"
        elif [ "$rc" -ne 1 ]; then
            echo "ERROR: grep failed (rc=$rc) on rule $id for $f" >&2
            exit 2
        fi
    done
done

# Transitive pass: which headers does each non-arch .c really include?
if [ -n "${CC:-}" ]; then
    for f in $files; do
        case "$f" in *.c) ;; *) continue ;; esac
        exempt "$f" board && continue
        # shellcheck disable=SC2086
        "$CC" -E ${CPPFLAGS:-} "$f" > "$tmp/pp"
        grep -o '^# [0-9]* "[^"]*"' "$tmp/pp" | sed 's/^# [0-9]* "\(.*\)"/\1/' \
            | grep "^$ROOT/arch/" | grep -v "^$ROOT/arch/[^/]*/include/arch/" \
            | sort -u > "$tmp/leak" || true
        if [ -s "$tmp/leak" ]; then
            sed "s#^#$f: arch-header: includes (transitively) #" "$tmp/leak" \
                | record "$f" arch-header
        fi
    done
fi

# The x86 vendor seam (ADR-0032, XL-021): arch/x86/common reaches a
# backend's guest state only through common/vendor.h -- never a backend's
# headers, its control block's fields (VMCB_* / VMCS_*), VMX's register
# cache and accessors (VMX_*, vmcs_read / vmcs_write; HV-058) or the vcpu /
# vm fields that hold them (->vmcb, ->npt_root, ...).
for f in $(find "$ROOT/arch/x86/common" -type f \( -name '*.c' -o -name '*.h' \) 2>/dev/null | sort); do
    perl -0777 -pe 's{(/\*.*?\*/)|(//[^\n]*)}{(my $c = $&) =~ s/[^\n]//g; $c}gse' "$f" > "$tmp/src"
    rc=0
    grep -En -- '#[[:space:]]*include[[:space:]]*[<"][^>"]*(svm|vmx)/|vmcb\.h|vmcs\.h|(^|[^A-Za-z0-9_])(VMCB|VMCS|VMX)_[A-Z0-9_]+|(^|[^A-Za-z0-9_])vmcs_(read|write)([^A-Za-z0-9_]|$)|(\.|->)(vmcb|vmcs|npt_root|ept_root)([^A-Za-z0-9_]|$)' \
        "$tmp/src" > "$tmp/hits" || rc=$?
    if [ "$rc" -eq 0 ]; then
        sed "s#^#$f: x86-vendor: #" "$tmp/hits" | record "$f" x86-vendor
    elif [ "$rc" -ne 1 ]; then
        echo "ERROR: grep failed (rc=$rc) on rule x86-vendor for $f" >&2
        exit 2
    fi
done

sort -u "$found" -o "$found"

if [ -s "$found" ]; then
    echo "FAIL: arch boundary crossed outside hypervisor/arch/:"
    while read -r f id; do
        sed 's/^/  /' "$(report_file "$f" "$id")"
    done < "$found"
    echo "  Move the code into arch/ behind a *_arch_* hook (see CLAUDE.md);"
    echo "  an x86-vendor hit goes behind arch/x86/common/vendor.h instead."
    status=1
else
    echo "PASS: arch boundary holds"
fi
exit "$status"
