/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * The fine-grained trap registers reset UNKNOWN. test-qemu-fgt starts
 * pCPU0 here instead of at the hypervisor: set every FEAT_FGT trap bit,
 * say so on the PL011, then enter the hypervisor, which must clear them
 * before its guest runs. QEMU resets them to 0, so without this stub a
 * hypervisor that never writes them passes.
 */
	.text
	mov	x9, #-1
	msr	S3_4_C1_C1_4, x9	/* HFGRTR_EL2 */
	msr	S3_4_C1_C1_5, x9	/* HFGWTR_EL2 */
	msr	S3_4_C1_C1_6, x9	/* HFGITR_EL2 */
	msr	S3_4_C3_C1_4, x9	/* HDFGRTR_EL2 */
	msr	S3_4_C3_C1_5, x9	/* HDFGWTR_EL2 */
	mov	x11, #0x09000000	/* qemu virt PL011 data register */
	adr	x13, msg
1:	ldrb	w12, [x13], #1
	cbz	w12, 2f
	str	w12, [x11]
	b	1b
2:	ldr	x10, =0x40080000	/* hypervisor entry, asserted by linker.lds */
	br	x10			/* x0 untouched: as QEMU left it */
msg:	.asciz	"fgt-dirty: FGT trap registers all ones\n"
	.balign	8
	.ltorg
