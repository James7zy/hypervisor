/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_PRINTK_H
#define HV_PRINTK_H

/* Supports: %s %c %d %u %x %lx %lu %%. No width, precision, floats, or %p. */
int printk(const char *fmt, ...);

/* HV-032: ACRN's severities (logmsg.h), lower is more severe. Every
 * message reaches the console; one at or above LOG_MEM_LEVEL also goes to
 * this pCPU's log buffer, when the Service VM registered one (debug
 * builds). printk is LOG_INFO. */
#define LOG_ERROR     3U
#define LOG_WARNING   4U
#define LOG_INFO      5U
#define LOG_DEBUG     6U
#define LOG_MEM_LEVEL LOG_INFO
int printk_level(unsigned int level, const char *fmt, ...);

/* Emit one raw character to the physical console, serialized with printk.
 * Used by the vuart TX path so guest output and hypervisor printk output never
 * interleave mid-character. A printk of one whole line never lands inside
 * the line these bytes leave open: it gets a line of its own, and the open
 * line is written out again before it goes on (print.c). */
void console_putc(char c);

/* Forget the open line kept for that (debug builds): its source is gone,
 * e.g. the focused VM was reset, and its next bytes start a new guest's
 * output -- a cut line must not be written out again in front of them. */
#ifdef CONFIG_DEBUG_UART
void console_line_drop(void);
#endif

#endif /* HV_PRINTK_H */
