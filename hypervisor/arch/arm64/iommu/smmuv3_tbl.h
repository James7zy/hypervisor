/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_IOMMU_SMMUV3_TBL_H
#define ARM64_IOMMU_SMMUV3_TBL_H

/*
 * HV-028/ARM (ADR-0043): the SMMUv3 formats (ARM IHI 0070) -- the 64-byte
 * stream table entry, the queue pointers, an event record and what the ID
 * registers must offer. Pure C over memory; the registers and commands are
 * in smmuv3.c. A domain's Stage-2 table is the CPU's format, built with
 * s2_table.c.
 */
#include <types.h>

/* A requester that may do no DMA: valid, Config = abort (no event). */
void smmu_ste_abort(u64 ste[8]);
/* A requester translated by Stage 2 only through `root` (the CPU's layout:
 * 39-bit input, level-1 start, 4 KB granule, 40-bit output, WB inner
 * shareable walks), tagged `vmid`. Faults are recorded (S2R): the event
 * queue reports a DMA outside the domain. */
void smmu_ste_s2(u64 ste[8], const u64 *root, u16 vmid);

/* A queue pointer is the entry index in its low log2 bits and a wrap bit
 * just above (higher bits are flags: ignored here). The queue is empty
 * when index and wrap of producer and consumer are equal. */
u32  smmu_q_inc(u32 ptr, u32 log2);
bool smmu_q_empty(u32 prod, u32 cons, u32 log2);

#define SMMU_EV_F_TRANSLATION 0x10U
#define SMMU_EV_F_ADDR_SIZE   0x11U
#define SMMU_EV_F_ACCESS      0x12U
#define SMMU_EV_F_PERMISSION  0x13U
struct smmu_event {
    u32  sid;
    u8   type;
    bool write;
    u64  addr;                  /* the input (DMA) address */
};
/* One 32-byte event record. */
void smmu_event_decode(const u64 ev[4], struct smmu_event *out);
/* A translation, address size, access or permission fault: the DMA at
 * `addr` was refused by the domain's tables. */
bool smmu_event_is_dma_fault(u8 type);

/* The stream table, command and event queue sizes the driver uses. */
#define SMMU_SID_BITS   8U      /* 256 STEs: bus 0 (see smmuv3.c) */
#define SMMU_CMDQ_LOG2  8U      /* 256 commands of 16 bytes: 4 KB */
#define SMMU_EVTQ_LOG2  7U      /* 128 events of 32 bytes: 4 KB */
/* NULL if the ID registers offer what the driver needs -- Stage 2,
 * AArch64 tables, little-endian walks, coherent access, the 4 KB granule,
 * a 40-bit output, room for the tables and queues above -- else what is
 * missing. */
const char *smmu_idr_unusable(u32 idr0, u32 idr1, u32 idr5);

/* smmuv3.c: find and enable the board's SMMUv3, every requester aborted. */
void smmuv3_init(void);

#endif /* ARM64_IOMMU_SMMUV3_TBL_H */
