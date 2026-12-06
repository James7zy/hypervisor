/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <printk.h>
#include <uart.h>
#include <spinlock.h>
#ifdef CONFIG_DEBUG_UART
#include <cpu.h>
#include <percpu.h>
#include <sbuf.h>
#endif

#include <stdarg.h>

/* Serialize printk across pCPUs so concurrent hypervisor output is not interleaved
 * character-by-character (M3.5). The only shared sink is the console UART. */
static struct spinlock print_lock = SPINLOCK_INIT;

#ifdef CONFIG_DEBUG_UART
/* HV-032: a message at or above LOG_MEM_LEVEL, as this pCPU's log buffer
 * gets it -- ACRN's "[<us>us][cpu=<n>][sev=<level>][seq=<n>]:" prefix,
 * then the text without its newline. All under print_lock. */
static char log_line[4U * SBUF_LOG_ELE];
static u32 log_len, log_seq;
static bool log_capture, log_quiet;
#endif

#ifdef CONFIG_DEBUG_UART
/*
 * The console's open line: what went out since its last newline, so a
 * whole hypervisor line (a printk of one line, "[vmN] ..." included) never
 * lands inside another source's unfinished line -- the focused VM's raw
 * bytes, the shell's echo. Such a printk starts a new line and leaves this
 * one cut; the next byte that continues it first writes it out again, so
 * both lines reach the console whole. All under print_lock.
 * ponytail: a line longer than line_buf is not written again -- its tail
 * goes on alone after the cut; grow line_buf if a gate ever needs more.
 */
static char line_buf[256];
static u32 line_len;
static bool line_long, line_cut, line_whole;

static void line_track(char c)
{
    if (line_cut) {
        line_cut = false;
        for (u32 i = 0U; i < line_len; i++) {
            uart_putc(line_buf[i]);
        }
    }
    if (c == '\n') {
        line_len = 0U;
        line_long = false;
    } else if (line_len < sizeof(line_buf)) {
        line_buf[line_len++] = c;
    } else {
        line_long = true;
    }
}

/* fmt prints one whole line of its own: not "\n..." (it ends the open
 * line: the shell's Enter) and not unterminated (the prompt, "\b \b"). */
static bool line_whole_fmt(const char *fmt)
{
    u32 n = 0U;

    while (fmt[n] != '\0') {
        n++;
    }
    return n != 0U && fmt[0] != '\n' && fmt[n - 1U] == '\n';
}

/* Before a whole line: end the open one, keeping it to write out again. */
static void line_cut_open(void)
{
    if (!line_cut && (line_len != 0U || line_long)) {
        uart_putc('\n');
        line_cut = !line_long;
        if (line_long) {
            line_len = 0U;
            line_long = false;
        }
    }
}
#endif

#ifdef CONFIG_DEBUG_UART
void console_line_drop(void)
{
    spin_lock(&print_lock);
    line_len = 0U;
    line_long = false;
    line_cut = false;
    spin_unlock(&print_lock);
}
#endif

/* Raw emit, no locking -- caller must already hold print_lock. */
static int emit_char_locked(char c)
{
#ifdef CONFIG_DEBUG_UART
    if (!line_whole)
        line_track(c);
    uart_putc(c);
#else
    (void)c;        /* HV-030 release: the UART is the Service VM's */
#endif
    return 1;
}

static int emit_char(char c)
{
#ifdef CONFIG_DEBUG_UART
    if (log_capture && log_len < sizeof(log_line))
        log_line[log_len++] = c;
    if (log_quiet)
        return 0;               /* the prefix: the log's, not the console's */
#endif
    return emit_char_locked(c);
}

void console_putc(char c)
{
    spin_lock(&print_lock);
    emit_char_locked(c);
    spin_unlock(&print_lock);
}

static int emit_string(const char *s)
{
    int n = 0;
    if (!s)
        s = "(null)";
    while (*s)
        n += emit_char(*s++);
    return n;
}

static int emit_signed(s64 v)
{
    char buf[24];
    int len = 0, n = 0;
    u64 mag;

    if (v < 0) {
        n += emit_char('-');
        mag = (u64)(-(v + 1)) + 1;
    } else {
        mag = (u64)v;
    }
    do {
        buf[len++] = (char)('0' + (mag % 10));
        mag /= 10;
    } while (mag);
    while (len--)
        n += emit_char(buf[len]);
    return n;
}

static int emit_unsigned(u64 v)
{
    char buf[24];
    int len = 0, n = 0;
    do {
        buf[len++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    while (len--)
        n += emit_char(buf[len]);
    return n;
}

static int emit_hex(u64 v)
{
    static const char digits[] = "0123456789abcdef";
    char buf[16];
    int len = 0, n = 0;
    do {
        buf[len++] = digits[v & 0xF];
        v >>= 4;
    } while (v);
    while (len--)
        n += emit_char(buf[len]);
    return n;
}

static int vprint_locked(const char *fmt, va_list ap)
{
    int n = 0;

    while (*fmt) {
        if (*fmt != '%') {
            n += emit_char(*fmt++);
            continue;
        }
        fmt++;
        switch (*fmt) {
        case '\0': goto done;
        case '%':  n += emit_char('%'); break;
        case 'c':  n += emit_char((char)va_arg(ap, int)); break;
        case 's':  n += emit_string(va_arg(ap, const char *)); break;
        case 'd':  n += emit_signed((s64)va_arg(ap, int)); break;
        case 'u':  n += emit_unsigned((u64)va_arg(ap, unsigned int)); break;
        case 'x':  n += emit_hex((u64)va_arg(ap, unsigned int)); break;
        case 'l':
            fmt++;
            if (*fmt == 'x') {
                n += emit_hex((u64)va_arg(ap, unsigned long));
            } else if (*fmt == 'u') {
                n += emit_unsigned((u64)va_arg(ap, unsigned long));
            } else {
                n += emit_char('%'); n += emit_char('l');
                if (*fmt) n += emit_char(*fmt); else goto done;
            }
            break;
        default:
            n += emit_char('%'); n += emit_char(*fmt); break;
        }
        fmt++;
    }
done:
    return n;
}

#ifdef CONFIG_DEBUG_UART
static void print_locked(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    (void)vprint_locked(fmt, ap);
    va_end(ap);
}
#endif

static int vprintk_level(u32 level, const char *fmt, va_list ap)
{
    int n;

    spin_lock(&print_lock);
#ifndef CONFIG_DEBUG_UART
    (void)level;                /* HV-030 release: no log buffer either */
#else
    log_capture = level <= LOG_MEM_LEVEL && sbuf_log_on();
    if (log_capture) {
        u64 now = cpu_arch_now(), hz = cpu_arch_timer_freq();

        log_len = 0;
        log_quiet = true;
        print_locked("[%luus][cpu=%u][sev=%u][seq=%u]:",
                     (unsigned long)(hz == 0U ? 0U :
                         now / hz * 1000000U + now % hz * 1000000U / hz),
                     (unsigned)current_vcpu_id(), (unsigned)level, ++log_seq);
        log_quiet = false;
    }
    line_whole = line_whole_fmt(fmt);
    if (line_whole)
        line_cut_open();
#endif
    n = vprint_locked(fmt, ap);
#ifdef CONFIG_DEBUG_UART
    line_whole = false;
    if (log_capture) {
        if (log_len != 0U && log_line[log_len - 1U] == '\n')
            log_len--;
        sbuf_log_put(log_line, log_len);
        log_capture = false;
    }
#endif
    spin_unlock(&print_lock);
    return n;
}

int printk_level(unsigned int level, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vprintk_level(level, fmt, ap);
    va_end(ap);
    return n;
}

int printk(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vprintk_level(LOG_INFO, fmt, ap);
    va_end(ap);
    return n;
}
