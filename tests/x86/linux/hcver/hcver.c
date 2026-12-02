// SPDX-License-Identifier: GPL-2.0-only
/*
 * XL-020: the Service VM's privilege, end to end on x86. Two VMMCALLs from
 * the guest kernel (the hypervisor refuses CPL 3): HC_VERSION, open to every
 * VM, and HC_VM_QUERY of VM2, which only the Service VM may ask about
 * another VM. ADR-0034: RAX = number in, status out; RDI = a1 in, value out.
 * A test tool, not part of the HSM (HSM-007/AMD wraps the same instruction).
 * shortcut: the hsm module now covers VM0's half; this stays as the only
 * non-Service witness of HC_EPERM -- drop it once a gate checks EPERM from
 * a VM other than the Service VM some other way.
 */
#include <linux/module.h>
#include <linux/printk.h>

#define HC_VERSION  0x000UL
#define HC_VM_QUERY 0x100UL

static long hc(unsigned long nr, unsigned long a1, unsigned long *val)
{
	register unsigned long rdi asm("rdi") = a1;
	unsigned long rax = nr;

	asm volatile("vmmcall" : "+a"(rax), "+r"(rdi) : : "memory");
	*val = rdi;
	return (long)rax;
}

static int __init hcver_init(void)
{
	unsigned long ver, state;
	long vrc = hc(HC_VERSION, 0, &ver);
	long qrc = hc(HC_VM_QUERY, 2, &state);

	pr_info("hcver: version rc=%ld ver=0x%lx query(vm2) rc=%ld state=0x%lx\n",
		vrc, ver, qrc, state);   /* raw: a refused query must leak nothing */
	return 0;
}
module_init(hcver_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("x86 Service VM hypercall privilege probe (test only)");
