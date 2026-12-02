/* SPDX-License-Identifier: BSD-3-Clause */
/* VMCB layout (AMD APM vol. 2, appendix B): the offsets HV-052 uses. */
#ifndef X86_SVM_VMCB_H
#define X86_SVM_VMCB_H

#include <types.h>

/* Control area */
#define VMCB_INTERCEPT_EXC 0x008U  /* one bit per exception vector */
#define VMCB_INTERCEPT3   0x00CU   /* INTR 0, NMI 1, CPUID 18, INVD 22, HLT 24,
                                      INVLPGA 26, IOIO 27, MSR 28, SHUTDOWN 31 */
#define VMCB_INTERCEPT4   0x010U   /* VMRUN 0, VMMCALL 1, VMLOAD 2, VMSAVE 3,
                                      STGI 4, CLGI 5, SKINIT 6, MONITOR 10,
                                      MWAIT 11, XSETBV 13 */
#define VMCB_IOPM_PA      0x040U
#define VMCB_MSRPM_PA     0x048U
#define VMCB_ASID         0x058U
#define VMCB_TLB_CONTROL  0x05CU
#define VMCB_VINTR        0x060U   /* V_TPR 3:0, V_IRQ 8, V_INTR_PRIO 19:16,
                                      V_IGN_TPR 20, V_INTR_MASKING 24 */
#define VMCB_INT_STATE    0x068U   /* bit 0: interrupt shadow */
#define VMCB_EXITCODE     0x070U
#define VMCB_EXITINFO1    0x078U
#define VMCB_EXITINFO2    0x080U
#define VMCB_EXITINTINFO  0x088U
#define VMCB_NP_ENABLE    0x090U
#define VMCB_EVENTINJ     0x0A8U
#define VMCB_N_CR3        0x0B0U
#define VMCB_CLEAN        0x0C0U
#define VMCB_NRIP         0x0C8U

/* State save area: segments are { u16 sel, u16 attr, u32 limit, u64 base } */
#define VMCB_ES           0x400U
#define VMCB_CS           0x410U
#define VMCB_SS           0x420U
#define VMCB_DS           0x430U
#define VMCB_FS           0x440U
#define VMCB_GS           0x450U
#define VMCB_GDTR         0x460U
#define VMCB_LDTR         0x470U
#define VMCB_IDTR         0x480U
#define VMCB_TR           0x490U
#define VMCB_CPL          0x4CBU
#define VMCB_EFER         0x4D0U
#define VMCB_CR4          0x548U
#define VMCB_CR3          0x550U
#define VMCB_CR0          0x558U
#define VMCB_DR7          0x560U
#define VMCB_DR6          0x568U
#define VMCB_RFLAGS       0x570U
#define VMCB_RIP          0x578U
#define VMCB_RSP          0x5D8U
#define VMCB_RAX          0x5F8U
#define VMCB_G_PAT        0x668U

/* Exit codes */
#define SVM_EXIT_EXC(v)   (0x040U + (v))
#define SVM_EXIT_INTR     0x060U
#define SVM_EXIT_VINTR    0x064U
#define SVM_EXIT_NMI      0x061U
#define SVM_EXIT_CPUID    0x072U
#define SVM_EXIT_HLT      0x078U
#define SVM_EXIT_IOIO     0x07BU
#define SVM_EXIT_MSR      0x07CU
#define SVM_EXIT_SHUTDOWN 0x07FU
#define SVM_EXIT_VMRUN    0x080U
#define SVM_EXIT_VMMCALL  0x081U
#define SVM_EXIT_VMLOAD   0x082U
#define SVM_EXIT_VMSAVE   0x083U
#define SVM_EXIT_STGI     0x084U
#define SVM_EXIT_CLGI     0x085U
#define SVM_EXIT_SKINIT   0x086U
#define SVM_EXIT_INVLPGA  0x07AU
#define SVM_EXIT_INVD     0x076U
#define SVM_EXIT_MONITOR  0x08AU
#define SVM_EXIT_MWAIT    0x08BU
#define SVM_EXIT_XSETBV   0x08DU
#define SVM_EXIT_NPF      0x400U

/* EFER */
#define EFER_SCE  (1ULL << 0)
#define EFER_LME  (1ULL << 8)
#define EFER_LMA  (1ULL << 10)
#define EFER_NXE  (1ULL << 11)
#define EFER_SVME (1ULL << 12)

#define V8(b, o)  (*(volatile u8 *)((b) + (o)))
#define V16(b, o) (*(volatile u16 *)((b) + (o)))
#define V32(b, o) (*(volatile u32 *)((b) + (o)))
#define V64(b, o) (*(volatile u64 *)((b) + (o)))

#endif /* X86_SVM_VMCB_H */
