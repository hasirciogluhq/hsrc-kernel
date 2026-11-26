#include <kernel/log.h>
#include <kernel/string.h>
#include <drivers/console/serial.h>

#include <stdarg.h>

/*
 * One formatter, two entry points: ksnprintf() for building strings and
 * klogf()/klogf_cat() for emitting a leveled line. Nothing here allocates.
 */

#define KLOG_LINE_MAX 192

struct out {
    char  *buf;
    size_t cap;
    size_t len;
};

static klog_level_t g_level = KLOG_INFO;

void klog_set_level(klog_level_t lvl)
{
    if (lvl > KLOG_LEVEL_MAX)
        lvl = KLOG_LEVEL_MAX;
    g_level = lvl;
}

klog_level_t klog_level(void)
{
    return g_level;
}

const char *klog_level_name(klog_level_t lvl)
{
    switch (lvl) {
    case KLOG_ERR:
        return "E";
    case KLOG_WARN:
        return "W";
    case KLOG_INFO:
        return "I";
    case KLOG_DBG:
        return "D";
    case KLOG_TRACE:
        return "T";
    default:
        return "?";
    }
}

static void out_ch(struct out *o, char c)
{
    if (o->len + 1u < o->cap)
        o->buf[o->len] = c;
    o->len++;
}

static void out_str(struct out *o, const char *s)
{
    if (!s)
        s = "(null)";
    while (*s)
        out_ch(o, *s++);
}

static void out_uint(struct out *o, uint32_t v, uint32_t base, int upper)
{
    char tmp[12];
    int n = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";

    if (base < 2u || base > 16u)
        base = 10u;
    do {
        tmp[n++] = digits[v % base];
        v /= base;
    } while (v && n < (int)sizeof(tmp));
    while (n--)
        out_ch(o, tmp[n]);
}

static void kvformat(struct out *o, const char *fmt, va_list ap)
{
    const char *p = fmt;

    while (p && *p) {
        if (*p != '%') {
            out_ch(o, *p++);
            continue;
        }
        p++;
        switch (*p) {
        case 's':
            out_str(o, va_arg(ap, const char *));
            break;
        case 'c':
            out_ch(o, (char)va_arg(ap, int));
            break;
        case 'd':
        case 'i': {
            int32_t v = va_arg(ap, int32_t);
            if (v < 0) {
                out_ch(o, '-');
                out_uint(o, (uint32_t)(-(int64_t)v), 10u, 0);
            } else {
                out_uint(o, (uint32_t)v, 10u, 0);
            }
            break;
        }
        case 'u':
            out_uint(o, va_arg(ap, uint32_t), 10u, 0);
            break;
        case 'x':
            out_uint(o, va_arg(ap, uint32_t), 16u, 0);
            break;
        case 'X':
            out_uint(o, va_arg(ap, uint32_t), 16u, 1);
            break;
        case 'p':
            out_str(o, "0x");
            out_uint(o, (uint32_t)(uintptr_t)va_arg(ap, void *), 16u, 0);
            break;
        case '%':
            out_ch(o, '%');
            break;
        case 0:
            return;
        default:
            out_ch(o, '%');
            out_ch(o, *p);
            break;
        }
        p++;
    }
}

static int finish(struct out *o)
{
    o->buf[o->len < o->cap ? o->len : o->cap - 1u] = 0;
    return (int)o->len;
}

int ksnprintf(char *buf, size_t cap, const char *fmt, ...)
{
    struct out o;
    va_list ap;

    if (!buf || !cap)
        return -1;
    o.buf = buf;
    o.cap = cap;
    o.len = 0;

    va_start(ap, fmt);
    kvformat(&o, fmt, ap);
    va_end(ap);
    return finish(&o);
}

int klogf_cat(const char *cat, klog_level_t lvl, const char *fmt, ...)
{
    char line[KLOG_LINE_MAX + 8];
    struct out o;
    va_list ap;
    int n;

    if (lvl > g_level || !fmt)
        return -1;

    o.buf = line;
    o.cap = sizeof(line);
    o.len = 0;

    out_ch(&o, '[');
    out_str(&o, klog_level_name(lvl));
    out_str(&o, "] ");
    if (cat)
        out_str(&o, cat);

    va_start(ap, fmt);
    kvformat(&o, fmt, ap);
    va_end(ap);
    n = finish(&o);
    if (n > 0)
        klog(line);
    return n;
}

int klogf(klog_level_t lvl, const char *fmt, ...)
{
    char line[KLOG_LINE_MAX + 8];
    struct out o;
    va_list ap;
    int n;

    if (lvl > g_level || !fmt)
        return -1;

    o.buf = line;
    o.cap = sizeof(line);
    o.len = 0;
    out_ch(&o, '[');
    out_str(&o, klog_level_name(lvl));
    out_str(&o, "] ");

    va_start(ap, fmt);
    kvformat(&o, fmt, ap);
    va_end(ap);
    n = finish(&o);
    if (n > 0)
        klog(line);
    return n;
}

void kpanic(const char *fmt, ...)
{
    char line[KLOG_LINE_MAX + 8];
    struct out o;
    va_list ap;

    klog("\n[E] PANIC: ");
    if (fmt) {
        o.buf = line;
        o.cap = sizeof(line);
        o.len = 0;
        va_start(ap, fmt);
        kvformat(&o, fmt, ap);
        va_end(ap);
        (void)finish(&o);
        klog(line);
    }
    klog("\n");
    for (;;)
        __asm__ volatile("cli; hlt");
}
