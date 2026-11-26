/*
 * Minimal kernel-log stubs for the host build.
 *
 * src/kernel/heap.c reports anomalies through kernel/log.h (kerr -> klogf) and
 * kpanic(). The host runner has no serial port, so these are quiet: the host
 * side asserts on the counters (heap_overruns/heap_double_frees/heap_audit)
 * instead of scraping log text.
 *
 * Signatures mirror include/kernel/log.h; C has no name mangling, so the ABI
 * matches even though the enum is spelled `int` here.
 */
#include <stdarg.h>

int klogf(int lvl, const char *fmt, ...)
{
    (void)lvl;
    (void)fmt;
    return 0;
}

int klogf_cat(const char *cat, int lvl, const char *fmt, ...)
{
    (void)cat;
    (void)lvl;
    (void)fmt;
    return 0;
}

void klog(const char *s)
{
    (void)s;
}

void kpanic(const char *fmt, ...)
{
    /* A panic in the allocator tests means the test itself asked for it. */
    (void)fmt;
    for (;;) {
    }
}
