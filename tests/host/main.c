/*
 * Host test runner (scripts/test.sh layer 1).
 *
 *   xmake build test-host    -> builds and runs this binary
 *   build/tests/host-tests   -> same thing, prints "ok N - name" / "not ok N"
 *
 * Exit code: 0 = all cases passed, 1 = at least one case failed.
 */
#include "host_test.h"

int ht_checks;
int ht_fails;
int ht_cases;
int ht_case_fails;
static int g_case_failed;
static const char *g_case_name;

void run_heap_tests(void);
void run_string_tests(void);

void ht_begin(const char *name)
{
    g_case_failed = 0;
    ht_case_fails = 0;
    g_case_name = name;
}

void ht_end(void)
{
    ht_cases++;
    if (ht_case_fails)
        g_case_failed = 1;
    if (g_case_failed)
        printf("not ok %d - %s\n", ht_cases, g_case_name ? g_case_name : "?");
    else
        printf("ok %d - %s\n", ht_cases, g_case_name ? g_case_name : "?");
    g_case_failed = 0;
}

int main(void)
{
    printf("1..10\n");
    run_heap_tests();
    run_string_tests();
    printf("# host: %d cases, %d checks, %d failures\n", ht_cases, ht_checks,
           ht_fails);
    if (ht_fails) {
        printf("FAIL host %d\n", ht_fails);
        return 1;
    }
    printf("PASS host\n");
    return 0;
}
