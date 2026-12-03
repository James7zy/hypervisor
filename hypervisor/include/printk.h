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
 * interleave mid-character. */
void console_putc(char c);

#endif /* HV_PRINTK_H */
