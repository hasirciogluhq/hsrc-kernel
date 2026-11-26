#ifndef HOST_TEST_H
#define HOST_TEST_H

/*
 * Host (PC) test harness — the fast layer of scripts/test.sh.
 *
 * These tests compile kernel/userspace *pure logic* units against the host
 * compiler, so allocator/string bugs surface in milliseconds instead of a
 * 40-second QEMU boot. Anything that needs interrupts, paging or a device
 * belongs in the in-kernel kunit suite instead (src/tests/kunit_suites.c).
 *
 * Note: the kernel allocator is single-threaded here — tests/host/shim provides
 * a no-op klock.h so src/kernel/heap.c builds unchanged on the host.
 */

/*
 * No libc headers here on purpose: include/kernel/types.h defines ssize_t/
 * off_t with 32-bit widths, which collides with the host SDK's definitions.
 * printf is all the harness needs.
 */
extern int printf(const char *fmt, ...);

extern int ht_checks;
extern int ht_fails;
extern int ht_cases;
extern int ht_case_fails;

void ht_begin(const char *name);
void ht_end(void);

#define HT_ASSERT(cond)                                                       \
    do {                                                                      \
        ht_checks++;                                                          \
        if (!(cond)) {                                                        \
            ht_fails++;                                                       \
            ht_case_fails++;                                                  \
            printf("    %s:%d: FAIL %s\n", __FILE__, __LINE__, #cond);         \
        }                                                                     \
    } while (0)

#define HT_ASSERT_NOT_NULL(p) HT_ASSERT((p) != 0)
#define HT_ASSERT_NULL(p) HT_ASSERT((p) == 0)

#define HT_EQ(a, b)                                                           \
    do {                                                                      \
        unsigned long long _ha = (unsigned long long)(a);                      \
        unsigned long long _hb = (unsigned long long)(b);                      \
        ht_checks++;                                                          \
        if (_ha != _hb) {                                                     \
            ht_fails++;                                                       \
            ht_case_fails++;                                                  \
            printf("    %s:%d: FAIL %s == %s (0x%llx != 0x%llx)\n", __FILE__,  \
                   __LINE__, #a, #b, _ha, _hb);                               \
        }                                                                     \
    } while (0)

#endif
