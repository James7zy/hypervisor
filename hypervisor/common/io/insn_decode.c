/* SPDX-License-Identifier: TBD */
/*
 * HV-024 RED stub: the real decoder lands in the GREEN commit. Returning
 * false keeps the host test compiling while every positive assertion fails.
 */
#include <insn_decode.h>

bool insn_decode(u32 esr, u32 insn, struct insn_access *out)
{
    (void)esr;
    (void)insn;
    if (out != NULL)
        *out = (struct insn_access){ 0 };
    return false;
}
