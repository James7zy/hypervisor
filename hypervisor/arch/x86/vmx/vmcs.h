/* SPDX-License-Identifier: BSD-3-Clause */
/* VMCS field encodings, exit reasons and control bits the backend uses (Intel
 * SDM vol. 3 appendix B and C; ACRN include/arch/x86/asm/vmx.h). */
#ifndef X86_VMX_VMCS_H
#define X86_VMX_VMCS_H

#include <types.h>

/* 16-bit */
#define VMCS_VPID               0x0000U
#define VMCS_PI_NV              0x0002U   /* posted interrupts: the notification vector */
#define VMCS_GUEST_ES_SEL       0x0800U   /* ES CS SS DS FS GS LDTR TR: + 2 each */
#define VMCS_GUEST_INTR_STATUS  0x0810U   /* virtual-interrupt delivery: SVI << 8 | RVI */
#define VMCS_HOST_ES_SEL        0x0C00U   /* ES CS SS DS FS GS TR: + 2 each */
/* 64-bit */
#define VMCS_MSR_BITMAP         0x2004U
#define VMCS_EXIT_MSR_STORE     0x2006U
#define VMCS_ENTRY_MSR_LOAD     0x200AU
#define VMCS_VIRTUAL_APIC       0x2012U   /* TPR shadow: the virtual-APIC page */
#define VMCS_APIC_ACCESS        0x2014U   /* virtualize APIC accesses: the APIC-access page */
#define VMCS_PI_DESC            0x2016U   /* posted interrupts: the descriptor */
#define VMCS_EPTP               0x201AU
#define VMCS_EOI_EXIT0          0x201CU   /* EOI-exit bitmap 0..3: + 2 each */
#define VMCS_GUEST_PHYS_ADDR    0x2400U
#define VMCS_LINK_PTR           0x2800U
#define VMCS_GUEST_DEBUGCTL     0x2802U
#define VMCS_GUEST_PAT          0x2804U
#define VMCS_GUEST_EFER         0x2806U
#define VMCS_HOST_PAT           0x2C00U
#define VMCS_HOST_EFER          0x2C02U
/* 32-bit */
#define VMCS_PIN_CTLS           0x4000U
#define VMCS_PROC_CTLS          0x4002U
#define VMCS_EXC_BITMAP         0x4004U
#define VMCS_CR3_TARGET_CNT     0x400AU
#define VMCS_EXIT_CTLS          0x400CU
#define VMCS_EXIT_MSR_STORE_CNT 0x400EU
#define VMCS_EXIT_MSR_LOAD_CNT  0x4010U
#define VMCS_ENTRY_CTLS         0x4012U
#define VMCS_ENTRY_MSR_LOAD_CNT 0x4014U
#define VMCS_ENTRY_INTR_INFO    0x4016U
#define VMCS_ENTRY_EXC_ERR      0x4018U
#define VMCS_ENTRY_INSTR_LEN    0x401AU
#define VMCS_TPR_THRESHOLD      0x401CU
#define VMCS_PROC_CTLS2         0x401EU
#define VMCS_INSTR_ERROR        0x4400U
#define VMCS_EXIT_REASON        0x4402U
#define VMCS_EXIT_INTR_INFO     0x4404U
#define VMCS_IDT_VEC_INFO       0x4408U
#define VMCS_IDT_VEC_ERR        0x440AU
#define VMCS_EXIT_INSTR_LEN     0x440CU
#define VMCS_GUEST_ES_LIMIT     0x4800U   /* ES CS SS DS FS GS LDTR TR GDTR IDTR: + 2 each */
#define VMCS_GUEST_ES_AR        0x4814U   /* ES CS SS DS FS GS LDTR TR: + 2 each */
#define VMCS_GUEST_CS_AR        0x4816U
#define VMCS_GUEST_SS_AR        0x4818U
#define VMCS_GUEST_INTR_STATE   0x4824U
#define VMCS_GUEST_ACTIVITY     0x4826U
#define VMCS_GUEST_SYSENTER_CS  0x482AU
#define VMCS_HOST_SYSENTER_CS   0x4C00U
/* natural width */
#define VMCS_CR0_MASK           0x6000U
#define VMCS_CR4_MASK           0x6002U
#define VMCS_CR0_SHADOW         0x6004U
#define VMCS_CR4_SHADOW         0x6006U
#define VMCS_EXIT_QUAL          0x6400U
#define VMCS_GUEST_CR0          0x6800U
#define VMCS_GUEST_CR3          0x6802U
#define VMCS_GUEST_CR4          0x6804U
#define VMCS_GUEST_ES_BASE      0x6806U   /* ES CS SS DS FS GS LDTR TR GDTR IDTR: + 2 each */
#define VMCS_GUEST_CS_BASE      0x6808U
#define VMCS_GUEST_DR7          0x681AU
#define VMCS_GUEST_RSP          0x681CU
#define VMCS_GUEST_RIP          0x681EU
#define VMCS_GUEST_RFLAGS       0x6820U
#define VMCS_GUEST_PENDING_DBG  0x6822U
#define VMCS_GUEST_SYSENTER_ESP 0x6824U
#define VMCS_GUEST_SYSENTER_EIP 0x6826U
#define VMCS_HOST_CR0           0x6C00U
#define VMCS_HOST_CR3           0x6C02U
#define VMCS_HOST_CR4           0x6C04U
#define VMCS_HOST_FS_BASE       0x6C06U
#define VMCS_HOST_GS_BASE       0x6C08U
#define VMCS_HOST_TR_BASE       0x6C0AU
#define VMCS_HOST_GDTR_BASE     0x6C0CU
#define VMCS_HOST_IDTR_BASE     0x6C0EU
#define VMCS_HOST_SYSENTER_ESP  0x6C10U
#define VMCS_HOST_SYSENTER_EIP  0x6C12U
#define VMCS_HOST_RSP           0x6C14U   /* vmx_run.S writes it */
#define VMCS_HOST_RIP           0x6C16U

/* Basic exit reasons (bits 15:0 of VMCS_EXIT_REASON; bit 31: entry failed) */
#define VMX_EXIT_EXC_NMI        0U
#define VMX_EXIT_EXT_INTR       1U
#define VMX_EXIT_TRIPLE_FAULT   2U
#define VMX_EXIT_INTR_WINDOW    7U
#define VMX_EXIT_NMI_WINDOW     8U
#define VMX_EXIT_CPUID          10U
#define VMX_EXIT_HLT            12U
#define VMX_EXIT_INVD           13U
#define VMX_EXIT_VMCALL         18U
#define VMX_EXIT_VMCLEAR        19U       /* 19..27: VMCLEAR .. VMXON */
#define VMX_EXIT_VMXON          27U
#define VMX_EXIT_MOV_CR         28U
#define VMX_EXIT_IO             30U
#define VMX_EXIT_RDMSR          31U
#define VMX_EXIT_WRMSR          32U
#define VMX_EXIT_MWAIT          36U
#define VMX_EXIT_MONITOR        39U
#define VMX_EXIT_TPR_BELOW      43U
#define VMX_EXIT_APIC_ACCESS    44U       /* fault-like: qual 15:12 type, 11:0 offset */
#define VMX_EXIT_EOI_INDUCED    45U       /* trap-like: qual 7:0 the vector */
#define VMX_EXIT_EPT_VIOLATION  48U
#define VMX_EXIT_INVEPT         50U
#define VMX_EXIT_INVVPID        53U
#define VMX_EXIT_XSETBV         55U
#define VMX_EXIT_APIC_WRITE     56U       /* trap-like: qual 11:0 offset */
#define VMX_EXIT_VMFUNC         59U

/* Interruption information (VM-entry, VM-exit, IDT-vectoring): vector
 * 7:0, type 10:8, error code valid 11, valid 31. */
#define VMX_INTR_VALID          (1U << 31)
#define VMX_INTR_ERRCODE        (1U << 11)
#define VMX_INTR_TYPE(i)        (((i) >> 8) & 7U)
#define VMX_INTR_EXT            0U
#define VMX_INTR_NMI            2U
#define VMX_INTR_HW_EXC         3U
#define VMX_INTR_PRIV_SW_EXC    5U  /* ICEBP's #DB */

#define PIN_POSTED_INTR         (1U << 7)
#define EXIT_ACK_INTR           (1U << 15)  /* the exit acknowledges an external interrupt */

#ifndef __ASSEMBLER__
/* Only on the pCPU whose current VMCS it is. */
static inline u64 vmcs_read(u32 field)
{
    u64 v;

    __asm__ volatile("vmread %1, %0" : "=r"(v) : "r"((u64)field) : "cc");
    return v;
}

static inline void vmcs_write(u32 field, u64 val)
{
    __asm__ volatile("vmwrite %0, %1" :: "r"(val), "r"((u64)field) : "cc", "memory");
}
#endif

#endif /* X86_VMX_VMCS_H */
