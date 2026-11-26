/*
 * Kernel unit tests (kunit=1 in /etc/environment runs this table).
 *
 * Scope: pure kernel mechanisms — memory, formatting, IRQ registry, events,
 * time, paging and scheduling priority. Anything that needs a userspace
 * process or a device stays out of here.
 */

#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/kunit.h>
#include <kernel/log.h>
#include <kernel/mm.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/string.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/vmm.h>

/* ---- heap --------------------------------------------------------------- */

static void heap_zalloc_zeroes(void)
{
    uint8_t *p = (uint8_t *)kzalloc(64);

    KUNIT_ASSERT_NOT_NULL(p);
    for (int i = 0; i < 64; i++)
        KUNIT_EXPECT_EQ(p[i], 0);
    kfree(p);
}

static void heap_realloc_preserves(void)
{
    uint8_t *p = (uint8_t *)kmalloc(16);
    uint8_t *q;

    KUNIT_ASSERT_NOT_NULL(p);
    memset(p, 0xAB, 16);
    q = (uint8_t *)krealloc(p, 256);
    KUNIT_ASSERT_NOT_NULL(q);
    for (int i = 0; i < 16; i++)
        KUNIT_EXPECT_EQ(q[i], 0xAB);
    kfree(q);
}

static void heap_strdup(void)
{
    char *s = kstrdup("kernel");

    KUNIT_ASSERT_NOT_NULL(s);
    KUNIT_ASSERT_EQ(strlen(s), 6);
    KUNIT_EXPECT_TRUE(strcmp(s, "kernel") == 0);
    kfree(s);
}

static void heap_calloc_overflow(void)
{
    KUNIT_ASSERT_NULL(kcalloc(0x80000000u, 4));
    KUNIT_ASSERT_NULL(kcalloc(0, 4));
}

/* ---- formatting --------------------------------------------------------- */

static void fmt_basic(void)
{
    char buf[64];

    KUNIT_ASSERT_TRUE(ksnprintf(buf, sizeof(buf), "%s/%d/%u/%x/%%", "a", -3, 7,
                                0xbeef) > 0);
    KUNIT_EXPECT_TRUE(strcmp(buf, "a/-3/7/beef/%") == 0);
}

static void fmt_truncates(void)
{
    char buf[8];

    (void)ksnprintf(buf, sizeof(buf), "0123456789");
    KUNIT_ASSERT_EQ(strlen(buf), 7); /* cap-1 + NUL */
}

/* ---- IRQ registry ------------------------------------------------------- */

static void irq_stub(uint32_t irq, void *ctx)
{
    int *hits = (int *)ctx;
    (void)irq;
    if (hits)
        (*hits)++;
}

static void irq_request_free(void)
{
    int hits = 0;
    int before;
    int id = irq_request(9, irq_stub, &hits, "kunit"); /* line 9 is unused */

    KUNIT_ASSERT_TRUE(id > 0);
    KUNIT_ASSERT_EQ(irq_handler_count(9), 1);
    before = hits;
    irq_stub(9, &hits); /* direct call: the test never raises a real IRQ */
    KUNIT_EXPECT_EQ(hits, before + 1);
    KUNIT_ASSERT_EQ(irq_free(9, irq_stub), 0);
    KUNIT_EXPECT_EQ(irq_handler_count(9), 0);
}

static void irq_shared_limit(void)
{
    int i;

    for (i = 0; i < (int)IRQ_MAX_HANDLERS; i++)
        KUNIT_EXPECT_TRUE(irq_request(13, irq_stub, NULL, "kunit") > 0);
    /* One more than the line allows must be refused. */
    KUNIT_ASSERT_TRUE(irq_request(13, irq_stub, NULL, "kunit") < 0);
    while (irq_free(13, irq_stub) == 0)
        ;
    KUNIT_EXPECT_EQ(irq_handler_count(13), 0);
}

/* ---- events (kevent) ---------------------------------------------------- */

static void event_signal_broadcast(void)
{
    int id = kevent_create();

    KUNIT_ASSERT_TRUE(id >= 0);
    KUNIT_EXPECT_TRUE(kevent_signal(id) >= 0);
    KUNIT_EXPECT_TRUE(kevent_broadcast(id) >= 0);
    KUNIT_ASSERT_EQ(kevent_destroy(id), 0);
}

/* ---- time --------------------------------------------------------------- */

static void time_monotonic(void)
{
    uint64_t a = time_mono_nsec_now();
    uint64_t b = time_mono_nsec_now();

    KUNIT_ASSERT_TRUE(b >= a);
    KUNIT_ASSERT_TRUE(time_rdtsc() != 0 || b > 0);
}

/* ---- paging ------------------------------------------------------------- */

static void vmm_map_translate_unmap(void)
{
    addrspace_t *as = addrspace_create();
    void *pages;
    uint32_t va = 0x30000000u;
    uint32_t pa;

    KUNIT_ASSERT_NOT_NULL(as);
    pages = mm_alloc_pages(2);
    KUNIT_ASSERT_NOT_NULL(pages);
    pa = (uint32_t)(uintptr_t)pages;

    KUNIT_ASSERT_EQ(vmm_map_pages(as, va, pa, 2, VMM_USER | VMM_WRITE), 0);
    KUNIT_EXPECT_EQ(vmm_va_to_pa(as, va), pa);
    KUNIT_EXPECT_EQ(vmm_va_to_pa(as, va + PAGE_SIZE), pa + PAGE_SIZE);

    KUNIT_ASSERT_EQ(vmm_unmap_pages(as, va, 2), 0);
    KUNIT_EXPECT_EQ(vmm_va_to_pa(as, va), 0);

    mm_free_pages(pages, 2);
    addrspace_destroy(as);
}

/* ---- scheduler ---------------------------------------------------------- */

static void sched_priority_clamp(void)
{
    /* Out of range priorities clamp instead of being rejected. */
    KUNIT_ASSERT_EQ(process_clamp_priority(99), PROC_PRIO_MAX);
    KUNIT_ASSERT_EQ(process_clamp_priority(-5), PROC_PRIO_MIN);
    KUNIT_ASSERT_EQ(process_clamp_priority(PROC_PRIO_DEF), PROC_PRIO_DEF);
    /* No thread with that tid: the setter must refuse, not crash. */
    KUNIT_EXPECT_EQ(process_set_priority(0x7fff, 3), -1);
}

static void sched_tick_params(void)
{
    sched_params_t p;

    memset(&p, 0, sizeof(p));
    scheduler_get_params(&p);
    KUNIT_EXPECT_TRUE(p.tick_us >= 500u && p.tick_us <= 100000u);
    KUNIT_EXPECT_TRUE(p.life_ticks > 0u);
}

/* ---- suites ------------------------------------------------------------- */

static const kunit_case_t heap_cases[] = {
    KUNIT_CASE(heap_zalloc_zeroes),
    KUNIT_CASE(heap_realloc_preserves),
    KUNIT_CASE(heap_strdup),
    KUNIT_CASE(heap_calloc_overflow),
};
KUNIT_SUITE(heap, heap_cases);

static const kunit_case_t fmt_cases[] = {
    KUNIT_CASE(fmt_basic),
    KUNIT_CASE(fmt_truncates),
};
KUNIT_SUITE(fmt, fmt_cases);

static const kunit_case_t irq_cases[] = {
    KUNIT_CASE(irq_request_free),
    KUNIT_CASE(irq_shared_limit),
};
KUNIT_SUITE(irq, irq_cases);

static const kunit_case_t event_cases[] = {
    KUNIT_CASE(event_signal_broadcast),
};
KUNIT_SUITE(event, event_cases);

static const kunit_case_t time_cases[] = {
    KUNIT_CASE(time_monotonic),
};
KUNIT_SUITE(time, time_cases);

static const kunit_case_t vmm_cases[] = {
    KUNIT_CASE(vmm_map_translate_unmap),
};
KUNIT_SUITE(vmm, vmm_cases);

static const kunit_case_t sched_cases[] = {
    KUNIT_CASE(sched_priority_clamp),
    KUNIT_CASE(sched_tick_params),
};
KUNIT_SUITE(sched, sched_cases);

extern const kunit_suite_t kunit_suite_heap;
extern const kunit_suite_t kunit_suite_fmt;
extern const kunit_suite_t kunit_suite_irq;
extern const kunit_suite_t kunit_suite_event;
extern const kunit_suite_t kunit_suite_time;
extern const kunit_suite_t kunit_suite_vmm;
extern const kunit_suite_t kunit_suite_sched;

const kunit_suite_t kunit_suites[] = {
    { "heap", heap_cases, (uint32_t)(sizeof(heap_cases) / sizeof(heap_cases[0])) },
    { "fmt", fmt_cases, (uint32_t)(sizeof(fmt_cases) / sizeof(fmt_cases[0])) },
    { "irq", irq_cases, (uint32_t)(sizeof(irq_cases) / sizeof(irq_cases[0])) },
    { "event", event_cases,
      (uint32_t)(sizeof(event_cases) / sizeof(event_cases[0])) },
    { "time", time_cases, (uint32_t)(sizeof(time_cases) / sizeof(time_cases[0])) },
    { "vmm", vmm_cases, (uint32_t)(sizeof(vmm_cases) / sizeof(vmm_cases[0])) },
    { "sched", sched_cases,
      (uint32_t)(sizeof(sched_cases) / sizeof(sched_cases[0])) },
    { NULL, NULL, 0 },
};
