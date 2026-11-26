/*
 * freestanding string/mem routines (src/lib/string.c) - used by every subsystem,
 * so their edge cases are worth locking down on the host.
 */
#include <kernel/string.h>

#include "host_test.h"

static void test_mem_basics(void)
{
    char a[16];
    char b[16];

    memset(a, 'x', sizeof(a));
    HT_EQ(a[0], 'x');
    HT_EQ(a[15], 'x');

    memset(b, 0, sizeof(b));
    memcpy(b, a, 8);
    HT_EQ(memcmp(a, b, 8), 0);
    HT_ASSERT(memcmp(a, b, 16) != 0);

    /* Overlapping move forwards and backwards. */
    memcpy(a, "abcdefgh", 8);
    memmove(a + 2, a, 6);
    HT_EQ(memcmp(a, "ababcdef", 8), 0);

    memcpy(a, "abcdefgh", 8);
    memmove(a, a + 2, 6);
    HT_EQ(memcmp(a, "cdefgh", 6), 0);
}

static void test_str_basics(void)
{
    char buf[32];

    HT_EQ(strlen(""), 0u);
    HT_EQ(strlen("kernel"), 6u);
    HT_EQ(strcmp("a", "a"), 0);
    HT_ASSERT(strcmp("a", "b") < 0);
    HT_ASSERT(strcmp("b", "a") > 0);
    HT_EQ(strncmp("abcdef", "abcxyz", 3), 0);
    HT_ASSERT(strncmp("abcdef", "abcxyz", 4) != 0);

    strcpy(buf, "hsrc");
    HT_EQ(strcmp(buf, "hsrc"), 0);
    memset(buf, 'z', sizeof(buf));
    strncpy(buf, "ab", 4);
    HT_EQ(buf[0], 'a');
    HT_EQ(buf[1], 'b');
    HT_EQ(buf[2], 0);
    HT_EQ(buf[3], 0);   /* strncpy pads the whole n with zeros */
    HT_EQ(buf[4], 'z'); /* ... and does not touch past n */
}

static void test_str_search(void)
{
    const char *hay = "cmdline: kunit=1 kstackpanic=1";

    HT_ASSERT_NOT_NULL(strstr(hay, "kunit=1"));
    HT_ASSERT_NOT_NULL(strstr(hay, ""));
    HT_ASSERT_NULL(strstr(hay, "nope"));
    HT_EQ(strstr(hay, "kstackpanic"), (char *)hay + 17);
    HT_ASSERT_NULL(strstr("abc", "abcd")); /* longer needle than haystack */

    HT_ASSERT_NOT_NULL(strchr(hay, ':'));
    HT_ASSERT_NULL(strchr(hay, '?'));
    HT_EQ(strchr("abc", '\0'), (char *)"abc" + 3);
}

void run_string_tests(void)
{
    ht_begin("string.mem");
    test_mem_basics();
    ht_end();

    ht_begin("string.str_basics");
    test_str_basics();
    ht_end();

    ht_begin("string.str_search");
    test_str_search();
    ht_end();
}
