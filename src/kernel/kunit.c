#include <kernel/kunit.h>
#include <kernel/log.h>
#include <kernel/string.h>

#include <stdarg.h>

/* Per-case state; the macros in kunit.h only call into these. */
static int g_case_failed;
static uint32_t g_case_checks;

void kunit_case_begin(void)
{
    g_case_failed = 0;
    g_case_checks = 0;
}

int kunit_case_failed(void)
{
    return g_case_failed;
}

void kunit_case_end(void)
{
}

void kunit_failf(const char *file, int line, const char *fmt, ...)
{
    char msg[160];
    char buf[96];
    struct {
        char *p;
        size_t n;
        size_t len;
    } o;
    va_list ap;
    const char *p = fmt;

    g_case_failed = 1;
    g_case_checks++;

    /* Minimal formatting: %s %x %u %d %c (tests only, no allocation). */
    o.p = buf;
    o.n = sizeof(buf);
    o.len = 0;
    va_start(ap, fmt);
    while (p && *p) {
        if (*p != '%') {
            if (o.len + 1u < o.n)
                o.p[o.len] = *p;
            o.len++;
            p++;
            continue;
        }
        p++;
        if (*p == 's') {
            const char *s = va_arg(ap, const char *);
            while (s && *s) {
                if (o.len + 1u < o.n)
                    o.p[o.len] = *s;
                o.len++;
                s++;
            }
        } else if (*p == 'c') {
            if (o.len + 1u < o.n)
                o.p[o.len] = (char)va_arg(ap, int);
            o.len++;
        } else if (*p == 'x' || *p == 'u' || *p == 'd') {
            uint32_t v = va_arg(ap, uint32_t);
            char tmp[12];
            int n = 0;
            uint32_t base = (*p == 'x') ? 16u : 10u;
            do {
                tmp[n++] = "0123456789abcdef"[v % base];
                v /= base;
            } while (v && n < (int)sizeof(tmp));
            while (n--) {
                if (o.len + 1u < o.n)
                    o.p[o.len] = tmp[n];
                o.len++;
            }
        }
        if (*p)
            p++;
    }
    va_end(ap);
    buf[o.len < o.n ? o.len : o.n - 1u] = 0;

    (void)ksnprintf(msg, sizeof(msg), "%s:%d %s", file ? file : "?", line, buf);
    kerr("[kunit] # %s\n", msg);
}

int kunit_run_all(void)
{
    const kunit_suite_t *s;
    uint32_t total = 0;
    uint32_t fails = 0;
    uint32_t n = 0;

    for (s = kunit_suites; s && s->name; s++)
        total += s->count;

    /*
     * TAP-ish, prefixed by "[kunit]" so scripts/test.sh can grep it out of a
     * boot log that also carries normal kernel output:
     *   [kunit] 1..N            plan
     *   [kunit] ok N - suite.case
     *   [kunit] not ok N - suite.case
     *   [kunit] # failure line (file:line what)
     *   [kunit] PASS n/n | FAIL f/n
     *   [kunit] DONE            terminator the harness waits for
     */
    kinfo("[kunit] 1..%u\n", total);
    for (s = kunit_suites; s && s->name; s++) {
        for (uint32_t i = 0; i < s->count; i++) {
            const kunit_case_t *c = &s->cases[i];

            kunit_case_begin();
            c->fn();
            kunit_case_end();
            n++;
            if (kunit_case_failed()) {
                fails++;
                kinfo("[kunit] not ok %u - %s.%s\n", n, s->name, c->name);
            } else {
                kinfo("[kunit] ok %u - %s.%s\n", n, s->name, c->name);
            }
        }
    }

    if (fails)
        kerr("[kunit] FAIL %u/%u\n", fails, n);
    else
        kinfo("[kunit] PASS %u/%u\n", n, n);
    klog("[kunit] DONE\n");
    return (int)fails;
}
