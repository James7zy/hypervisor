/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_SPI_Q_H
#define HV_SPI_Q_H

#include <types.h>

/* HV-019: the SPI waiting set behind the single SPI list register. Both the
 * console (software) and a passed-through SPI (hardware-linked) share LR1, so
 * at most one is in flight; the rest wait here. Depth 2 covers console + one
 * passthrough source; over that the newest is dropped and counted. Arch-
 * neutral so the host test can drive it. */

#define SPI_Q_DEPTH 2U

struct spi_q_ent {
    u32 intid;
    u32 phys;    /* 0 = software injection; else the physical INTID (HW=1) */
};

struct spi_q {
    struct spi_q_ent e[SPI_Q_DEPTH];
    u32 n;
    u32 drops;
};

void spi_q_reset(struct spi_q *q);
/* Append unless the INTID is already queued; false when full (counted). */
bool spi_q_push(struct spi_q *q, u32 intid, u32 phys);
/* FIFO pop; false when empty. */
bool spi_q_take(struct spi_q *q, struct spi_q_ent *out);
/* Drop a queued INTID (guest cleared it via ICPENDR); true if it was queued. */
bool spi_q_remove(struct spi_q *q, u32 intid);

#endif /* HV_SPI_Q_H */
