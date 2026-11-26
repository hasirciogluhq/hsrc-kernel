#ifndef KERNEL_KUNIT_H
#define KERNEL_KUNIT_H

#include <kernel/types.h>

/*
 * Kernel unit tests, KUnit-flavoured but linker- and heap-free: suites are a
 * static table, results go out as TAP on the kernel log. Enabled by
 * "kunit=1" in /etc/environment, so a normal boot pays nothing but the
 * table in .rodata.
 *
 *   static void heap_zalloc(void) {
 *       void *p = kzalloc(32);
 *       KUNIT_ASSERT_NOT_NULL(p);
 *       kfree(p);
 *   }
 *   static const kunit_case_t heap_cases[] = { KUNIT_CASE(heap_zalloc) };
 *   KUNIT_SUITE(heap, heap_cases);
 */

typedef void (*kunit_fn_t)(void);

typedef struct kunit_case {
    const char *name;
    kunit_fn_t  fn;
} kunit_case_t;

typedef struct kunit_suite {
    const char *name;
    const kunit_case_t *cases;
    uint32_t    count;
} kunit_suite_t;

/* Provided by kunit.c */
void kunit_case_begin(void);
int  kunit_case_failed(void);
void kunit_case_end(void);
void kunit_failf(const char *file, int line, const char *fmt, ...);

/* The table lives in the test translation unit, NULL name terminated. */
extern const kunit_suite_t kunit_suites[];

int kunit_run_all(void);

#define KUNIT_CASE(fn) { #fn, fn }

#define KUNIT_SUITE(name, cases)                                              \
    const kunit_suite_t kunit_suite_##name = {                                \
        #name, cases, (uint32_t)(sizeof(cases) / sizeof((cases)[0]))          \
    }

#define KUNIT_ASSERT_TRUE(cond)                                               \
    do {                                                                      \
        if (!(cond)) {                                                        \
            kunit_failf(__FILE__, __LINE__, "assert_true(%s)", #cond);        \
            return;                                                           \
        }                                                                     \
    } while (0)

#define KUNIT_ASSERT_FALSE(cond) KUNIT_ASSERT_TRUE(!(cond))

#define KUNIT_ASSERT_NULL(p) KUNIT_ASSERT_TRUE((p) == NULL)
#define KUNIT_ASSERT_NOT_NULL(p) KUNIT_ASSERT_TRUE((p) != NULL)

#define KUNIT_ASSERT_EQ(a, b)                                                 \
    do {                                                                      \
        uint32_t _va = (uint32_t)(a);                                         \
        uint32_t _vb = (uint32_t)(b);                                         \
        if (_va != _vb) {                                                     \
            kunit_failf(__FILE__, __LINE__, "%s == %s (0x%x != 0x%x)", #a,    \
                        #b, _va, _vb);                                        \
            return;                                                           \
        }                                                                     \
    } while (0)

#define KUNIT_ASSERT_NE(a, b)                                                 \
    do {                                                                      \
        if ((uint32_t)(a) == (uint32_t)(b)) {                                 \
            kunit_failf(__FILE__, __LINE__, "%s != %s", #a, #b);              \
            return;                                                           \
        }                                                                     \
    } while (0)

/* Non-fatal checks: keep going, count the failure. */
#define KUNIT_EXPECT_TRUE(cond)                                               \
    do {                                                                      \
        if (!(cond))                                                          \
            kunit_failf(__FILE__, __LINE__, "expect_true(%s)", #cond);        \
    } while (0)

#define KUNIT_EXPECT_EQ(a, b)                                                 \
    do {                                                                      \
        uint32_t _va = (uint32_t)(a);                                         \
        uint32_t _vb = (uint32_t)(b);                                         \
        if (_va != _vb)                                                       \
            kunit_failf(__FILE__, __LINE__, "%s == %s (0x%x != 0x%x)", #a,    \
                        #b, _va, _vb);                                        \
    } while (0)

#endif /* KERNEL_KUNIT_H */
