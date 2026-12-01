/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-019: the SPI waiting set (see spi_q.h). */
#include <types.h>
#include <spi_q.h>

void spi_q_reset(struct spi_q *q)
{
    q->n = 0;
    q->drops = 0;
}

bool spi_q_push(struct spi_q *q, u32 intid, u32 phys)
{
    for (u32 i = 0; i < q->n; i++)
        if (q->e[i].intid == intid)
            return true;                 /* already queued: coalesce */
    if (q->n >= SPI_Q_DEPTH) {
        q->drops++;
        return false;
    }
    q->e[q->n].intid = intid;
    q->e[q->n].phys  = phys;
    q->n++;
    return true;
}

bool spi_q_take(struct spi_q *q, struct spi_q_ent *out)
{
    if (q->n == 0)
        return false;
    *out = q->e[0];
    for (u32 i = 1; i < q->n; i++)
        q->e[i - 1] = q->e[i];
    q->n--;
    return true;
}

bool spi_q_remove(struct spi_q *q, u32 intid)
{
    for (u32 i = 0; i < q->n; i++) {
        if (q->e[i].intid != intid)
            continue;
        for (u32 j = i + 1; j < q->n; j++)
            q->e[j - 1] = q->e[j];
        q->n--;
        return true;
    }
    return false;
}
