/*
 * Kernel unit tests (kunit=1 in /etc/environment runs this table).
 *
 * Scope: pure kernel mechanisms — memory, formatting, IRQ registry, events,
 * time, paging and scheduling priority. Anything that needs a userspace
 * process or a device stays out of here.
 */

#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/kshell.h>
#include <kernel/ktimer.h>
#include <kernel/kunit.h>
#include <arch/x86/irq.h>
#include <kernel/log.h>
#include <kernel/mm.h>
#include <kernel/process.h>
#include <kernel/process_callbacks.h>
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

/*
 * Debug instrumentation contract: poison fill on alloc, 0xDD on free, redzone
 * overrun detected at kfree, double free counted. This is the class of bug that
 * costs days (see B2 in task.md), so it gets a test of its own.
 */
static void heap_poison_and_redzone(void)
{
    uint8_t *p;
    size_t cap;
    uint32_t bad0;
    uint32_t dbl0;

    bad0 = heap_overruns();
    dbl0 = heap_double_frees();
    heap_set_poison(1);

    p = (uint8_t *)kmalloc(64);
    KUNIT_ASSERT_NOT_NULL(p);
    KUNIT_EXPECT_EQ(p[0], HEAP_POISON_ALLOC);
    KUNIT_EXPECT_EQ(p[63], HEAP_POISON_ALLOC);

    cap = heap_block_capacity(p);
    KUNIT_ASSERT_TRUE(cap >= 64u);
    p[cap] = 0x5A; /* write into the redzone -> overrun must be counted */
    kfree(p);
    KUNIT_EXPECT_EQ(heap_overruns(), bad0 + 1u);

    p = (uint8_t *)kmalloc(32);
    KUNIT_ASSERT_NOT_NULL(p);
    kfree(p);
    KUNIT_EXPECT_EQ(p[0], HEAP_POISON_FREE); /* freed memory is obviously dead */
    kfree(p);                              /* double free */
    KUNIT_EXPECT_EQ(heap_double_frees(), dbl0 + 1u);

    heap_set_poison(0);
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

/* PROT enforcement: a mapping demoted to read-only must lose VMM_WRITE in the
 * page table itself (not just in the VMA record). */
static void vmm_protect_revokes_write(void)
{
    addrspace_t *as = addrspace_create();
    void *pages;
    uint32_t va = 0x31000000u;
    uint32_t pa;
    uint32_t gen;

    KUNIT_ASSERT_NOT_NULL(as);
    pages = mm_alloc_pages(1);
    KUNIT_ASSERT_NOT_NULL(pages);
    pa = (uint32_t)(uintptr_t)pages;
    KUNIT_ASSERT_EQ(vmm_map_pages(as, va, pa, 1, VMM_USER | VMM_WRITE), 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(as, va) & VMM_WRITE) != 0);

    gen = as->tlb_gen;
    KUNIT_ASSERT_EQ(vmm_protect_pages(as, va, 1, VMM_USER), 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(as, va) & VMM_WRITE) == 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(as, va) & VMM_USER) != 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(as, va) & VMM_PRESENT) != 0);
    /* PTE mutation must request a TLB invalidation. */
    KUNIT_EXPECT_TRUE(as->tlb_gen > gen);

    mm_free_pages(pages, 1);
    addrspace_destroy(as);
}

/* Every unmap bumps tlb_gen so a stale translation can never survive on a CPU
 * that had this address space bound. */
static void vmm_unmap_bumps_tlb_gen(void)
{
    addrspace_t *as = addrspace_create();
    void *pages;
    uint32_t va = 0x32000000u;
    uint32_t gen;

    KUNIT_ASSERT_NOT_NULL(as);
    pages = mm_alloc_pages(1);
    KUNIT_ASSERT_NOT_NULL(pages);
    KUNIT_ASSERT_EQ(vmm_map_pages(as, va, (uint32_t)(uintptr_t)pages, 1,
                                  VMM_USER | VMM_WRITE), 0);
    gen = as->tlb_gen;
    KUNIT_ASSERT_EQ(vmm_unmap_pages(as, va, 1), 0);
    KUNIT_EXPECT_TRUE(as->tlb_gen > gen);
    KUNIT_EXPECT_EQ(vmm_va_to_pa(as, va), 0);
    KUNIT_EXPECT_EQ(vmm_page_flags(as, va), 0);
    mm_free_pages(pages, 1);
    addrspace_destroy(as);
}

/* ---- mm (end-to-end through the real fault / mprotect paths) ------------- */

/*
 * Synthetic process: mm_fault()/mm_protect() only read leader fields
 * (is_user, as, vmas[], ustack_*) - exactly what the syscall layer hands them.
 * Static storage: process_t does not fit comfortably on a kernel stack.
 */
static process_t g_fake;

static void fake_process_init(uint32_t va, int prot)
{
    process_t *p = &g_fake;

    memset(p, 0, sizeof(*p));
    p->pid = 1;
    p->tid = 1;
    p->group = NULL;
    p->is_user = 1;
    p->as = addrspace_create();
    if (!p->as)
        return;
    p->vmas[0].start = va;
    p->vmas[0].end = va + PAGE_SIZE;
    p->vmas[0].prot = prot;
    p->vmas[0].flags = MAP_PRIVATE;
    p->vmas[0].fd = -1;
    p->vmas[0].pages = mm_alloc_pages(1);
    p->vmas[0].npages = 1;
    p->vmas[0].used = 1;
}

static void fake_process_free(void)
{
    process_t *p = &g_fake;

    if (p->vmas[0].pages)
        mm_free_pages(p->vmas[0].pages, 1);
    if (p->as)
        addrspace_destroy(p->as);
    p->as = NULL;
    p->vmas[0].used = 0;
    p->vmas[0].pages = NULL;
}

/* A read-only VMA must not be faulted in writable, and a write fault on it is
 * a real fault (this is the hole that made PROT_READ a lie). */
static void mm_readonly_fault_not_writable(void)
{
    const uint32_t va = 0x33000000u;
    process_t *p = &g_fake;

    fake_process_init(va, PROT_READ);
    KUNIT_ASSERT_NOT_NULL(p->as);
    KUNIT_ASSERT_NOT_NULL(p->vmas[0].pages);

    /* Write to a read-only mapping: refused before any mapping happens. */
    KUNIT_EXPECT_EQ((uint32_t)mm_fault(p, va, 0x3), 0xFFFFFFFFu);
    /* Read fault: serviced, but the PTE must stay read-only. */
    KUNIT_ASSERT_EQ(mm_fault(p, va, 0x1), 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(p->as, va) & VMM_PRESENT) != 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(p->as, va) & VMM_USER) != 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(p->as, va) & VMM_WRITE) == 0);
    /* ... and still refused now that the page is present. */
    KUNIT_EXPECT_EQ((uint32_t)mm_fault(p, va, 0x3), 0xFFFFFFFFu);

    fake_process_free();
}

/* mm_protect() is what SYS_MPROTECT calls: demote a writable mapping, prove the
 * write is refused afterwards, and reject ranges it cannot honour. */
static void mm_protect_demotes_mapping(void)
{
    const uint32_t va = 0x34000000u;
    process_t *p = &g_fake;

    fake_process_init(va, PROT_READ | PROT_WRITE);
    KUNIT_ASSERT_NOT_NULL(p->as);
    KUNIT_ASSERT_EQ(mm_fault(p, va, 0x2), 0); /* writable fault-in */
    KUNIT_EXPECT_TRUE((vmm_page_flags(p->as, va) & VMM_WRITE) != 0);

    KUNIT_ASSERT_EQ(mm_protect(p, va, PAGE_SIZE, PROT_READ), 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(p->as, va) & VMM_WRITE) == 0);
    KUNIT_EXPECT_EQ((uint32_t)mm_fault(p, va, 0x3), 0xFFFFFFFFu);

    /* Unaligned address, and a range outside every VMA, are refused. */
    KUNIT_EXPECT_EQ((uint32_t)mm_protect(p, va + 4, PAGE_SIZE, PROT_READ),
                    (uint32_t)-EINVAL);
    KUNIT_EXPECT_EQ((uint32_t)mm_protect(p, 0x3A000000u, PAGE_SIZE, PROT_READ),
                    (uint32_t)-EINVAL);

    fake_process_free();
}

/* A stack access below its reserve is reported as an overflow, not as a random
 * bad address (exception.c keys its message off this code). */
static void mm_stack_overflow_reports(void)
{
    process_t *p = &g_fake;
    uint32_t below;

    fake_process_init(0x35000000u, PROT_READ | PROT_WRITE);
    KUNIT_ASSERT_NOT_NULL(p->vmas[0].pages);
    p->ustack_size = PAGE_SIZE;
    p->ustack_base = (uint32_t *)p->vmas[0].pages;

    below = USER_STACK_TOP - 2u * PAGE_SIZE;
    KUNIT_EXPECT_EQ((uint32_t)mm_fault(p, below, 0x2),
                    (uint32_t)MM_FAULT_STACK_OVERFLOW);

    /* Inside the reserve: grows the stack and maps it writable. */
    KUNIT_ASSERT_EQ(mm_fault(p, USER_STACK_TOP - PAGE_SIZE, 0x2), 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(p->as, USER_STACK_TOP - PAGE_SIZE) &
                       VMM_WRITE) != 0);

    p->ustack_base = NULL;
    p->ustack_size = 0;
    fake_process_free();
}

/* Late MMIO identity mapping (PCI BARs): in the shared kernel tables, U=0. */
static void vmm_identity_map_mmio(void)
{
    const uint32_t pa = 0xE0000000u;
    addrspace_t *kas = vmm_kernel_as();

    KUNIT_ASSERT_NOT_NULL(kas);
    KUNIT_ASSERT_EQ(vmm_identity_map_range(pa, PAGE_SIZE), 0);
    KUNIT_EXPECT_EQ(vmm_va_to_pa(kas, pa), pa);
    KUNIT_EXPECT_TRUE((vmm_page_flags(kas, pa) & VMM_PRESENT) != 0);
    KUNIT_EXPECT_TRUE((vmm_page_flags(kas, pa) & VMM_USER) == 0);
}

/* Index/stats consistency: the derived ready list must agree with the table,
 * and the counters must be sane. This is the regression guard for T2.1/T2.4. */
static void sched_stats_consistency(void)
{
    process_t **tab = process_table();
    sched_stats_t st;
    uint32_t manual = 0;

    scheduler_ready_dirty();
    (void)scheduler_has_runnable_apps(); /* forces the index rebuild */
    scheduler_stats(&st);

    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = tab[i];
        if (!p || p->is_idle)
            continue;
        if (p->state == PROC_READY || p->state == PROC_RUNNING)
            manual++;
    }
    KUNIT_EXPECT_EQ(st.runnable, manual);
    KUNIT_EXPECT_TRUE(st.ready_peak >= st.runnable);
    KUNIT_EXPECT_TRUE(st.tick_us >= 500u && st.tick_us <= 100000u);
}

/* ---- kernel stack ------------------------------------------------------- */

/* No hardware guard page (identity-mapped heap), so the canary + bounds check
 * is the detector. This pins its contract. */
static void kstack_canary_detects_overflow(void)
{
    static uint32_t stack[PROC_KSTACK_SIZE / 4] __attribute__((aligned(16)));
    process_t p;

    memset(&p, 0, sizeof(p));
    p.kstack_base = stack;
    p.kstack_top = (uint32_t)(uintptr_t)stack + PROC_KSTACK_SIZE;
    stack[0] = PROC_KSTACK_CANARY;
    KUNIT_ASSERT_EQ(process_kstack_ok(&p), 0);

    stack[0] = 0xDEADBEEFu; /* simulated overflow into the guard word */
    KUNIT_EXPECT_EQ(process_kstack_ok(&p), 0xFFFFFFFFu);

    stack[0] = PROC_KSTACK_CANARY;
    p.kstack_top = (uint32_t)(uintptr_t)stack + PROC_KSTACK_SIZE - 4;
    KUNIT_EXPECT_EQ(process_kstack_ok(&p), 0xFFFFFFFFu); /* bogus geometry */

    p.kstack_top = 0;
    KUNIT_EXPECT_EQ(process_kstack_ok(&p), 0xFFFFFFFFu);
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

/* ---- FAZ 3: ktimer / workqueue / kthread -------------------------------- */

static volatile uint32_t g_kt_hits;
static volatile uint32_t g_wq_order[8];
static volatile uint32_t g_wq_n;
static volatile uint32_t g_wq_done;

static void kt_bump(void *arg)
{
    (void)arg;
    g_kt_hits++;
}

/*
 * Wait (tick granularity) until pred() is true or the budget runs out.
 *
 * Uses process_suspend(), not "sti; hlt": the timer IRQ is delivered to CPU 0
 * only, so a thread that migrates to another CPU would halt forever.
 */
static int wait_ticks(uint32_t max_ticks, int (*pred)(void))
{
    uint64_t end = irq_timer_ticks() + max_ticks;

    /* Spin, do not block: this also proves the timer IRQ preempts a busy
     * kernel thread (it does the same job as a preemption self-test). */
    while (irq_timer_ticks() < end) {
        if (pred && pred())
            return 0;
        __asm__ volatile("pause" ::: "memory");
    }
    return (pred && pred()) ? 0 : -1;
}

static int kt_fired_1(void) { return g_kt_hits >= 1u; }
static int kt_fired_2(void) { return g_kt_hits >= 2u; }

static void ktimer_oneshot(void)
{
    int id;

    g_kt_hits = 0;
    id = ktimer_start(2000u, kt_bump, NULL); /* ~2 ms */
    KUNIT_ASSERT_TRUE(id > 0);
    KUNIT_EXPECT_TRUE(wait_ticks(200u, kt_fired_1) == 0);
    KUNIT_EXPECT_EQ(g_kt_hits, 1u);
    /* one-shot: never fires again */
    (void)wait_ticks(6u, kt_fired_2);
    KUNIT_EXPECT_EQ(g_kt_hits, 1u);
    KUNIT_EXPECT_EQ(ktimer_pending(), 0u);
    KUNIT_EXPECT_EQ(ktimer_cancel(id), -ENOENT);
}

static void ktimer_periodic_cancel(void)
{
    int id;
    uint32_t before;

    g_kt_hits = 0;
    id = ktimer_start_periodic(2000u, kt_bump, NULL);
    KUNIT_ASSERT_TRUE(id > 0);
    KUNIT_EXPECT_TRUE(wait_ticks(200u, kt_fired_2) == 0);
    KUNIT_EXPECT_TRUE(ktimer_pending() >= 1u);
    KUNIT_EXPECT_EQ(ktimer_cancel(id), 0);
    before = g_kt_hits;
    (void)wait_ticks(8u, NULL);
    KUNIT_EXPECT_EQ(g_kt_hits, before); /* cancelled means silent */
    KUNIT_EXPECT_EQ(ktimer_cancel(0x7FFFFFFF), -ENOENT);
}

static void ktimer_params_rejected(void)
{
    KUNIT_EXPECT_TRUE(ktimer_start(0, kt_bump, NULL) < 0);
    KUNIT_EXPECT_TRUE(ktimer_start(1000u, NULL, NULL) < 0);
    KUNIT_EXPECT_TRUE(ktimer_start_periodic(0, kt_bump, NULL) < 0);
}

static void wq_item(void *arg)
{
    uint32_t slot = (uint32_t)(uintptr_t)arg;

    if (g_wq_n < 8u)
        g_wq_order[g_wq_n++] = slot;
    g_wq_done++;
}

static void wq_order_and_flush(void)
{
    g_wq_n = 0;
    g_wq_done = 0;
    KUNIT_EXPECT_EQ(workqueue_submit(wq_item, (void *)(uintptr_t)1u), 0);
    KUNIT_EXPECT_EQ(workqueue_submit(wq_item, (void *)(uintptr_t)2u), 0);
    KUNIT_EXPECT_EQ(workqueue_submit(wq_item, (void *)(uintptr_t)3u), 0);
    KUNIT_EXPECT_TRUE(workqueue_submit(NULL, NULL) < 0);
    KUNIT_EXPECT_TRUE(workqueue_flush(3000u) == 0);
    KUNIT_EXPECT_EQ(workqueue_pending(), 0u);
    KUNIT_EXPECT_EQ(g_wq_done, 3u);
    KUNIT_EXPECT_EQ(g_wq_order[0], 1u);
    KUNIT_EXPECT_EQ(g_wq_order[1], 2u);
    KUNIT_EXPECT_EQ(g_wq_order[2], 3u);
}

static volatile int g_kthread_ran;

static void kthread_body(void *arg)
{
    g_kthread_ran = 1 + (int)(uintptr_t)arg;
}

static void kthread_create_join(void)
{
    pid_t tid;

    g_kthread_ran = 0;
    tid = kthread_create("kunit-kt", kthread_body, (void *)(uintptr_t)41u);
    KUNIT_ASSERT_TRUE(tid > 0);
    KUNIT_EXPECT_EQ(kthread_join(tid), 0);
    KUNIT_EXPECT_EQ(g_kthread_ran, 42);
    KUNIT_EXPECT_TRUE(kthread_create("bad", NULL, NULL) < 0);
}

static void kshell_exec_basics(void)
{
    KUNIT_EXPECT_EQ(kshell_exec("help"), 0);
    KUNIT_EXPECT_EQ(kshell_exec("mem"), 0);
    KUNIT_EXPECT_EQ(kshell_exec("ps"), 0);
    KUNIT_EXPECT_EQ(kshell_exec("sched"), 0);
    KUNIT_EXPECT_EQ(kshell_exec("timers"), 0);
    KUNIT_EXPECT_EQ(kshell_exec("proccb"), 0);
    KUNIT_EXPECT_TRUE(kshell_exec("no-such-command") < 0);
}

/* ---- process callbacks (ObRegisterCallbacks benzeri) --------------------- */

static volatile uint32_t g_pcb_denies;
static volatile uint32_t g_pcb_creates;
static volatile uint32_t g_pcb_exits;
static volatile uint32_t g_pcb_last_access;
static volatile pid_t    g_pcb_last_pid;
static volatile int      g_pcb_reentrant_rc;

static int pcb_deny_query(process_callback_info_t *info)
{
    KUNIT_EXPECT_EQ(info->magic, PROCESS_CALLBACK_MAGIC);
    KUNIT_EXPECT_EQ(info->phase, PROCESS_CALLBACK_PRE);
    if (info->access_requested & PROCESS_ACCESS_QUERY) {
        info->denied = 1;
        g_pcb_denies++;
        g_pcb_last_access = info->access_requested;
        g_pcb_last_pid = info->target_pid;
    }
    return 0;
}

static int pcb_mask_query(process_callback_info_t *info)
{
    info->access_granted &= ~PROCESS_ACCESS_QUERY;
    return 0;
}

static int pcb_create_seen(process_callback_info_t *info)
{
    if (info->type == PROCESS_CALLBACK_CREATE) {
        g_pcb_creates++;
        g_pcb_last_pid = info->target_pid;
    } else if (info->type == PROCESS_CALLBACK_EXIT) {
        g_pcb_exits++;
    }
    return 0;
}

static int pcb_try_register_inside(process_callback_info_t *info)
{
    process_callback_registration_t reg;
    uint32_t handle = 0;

    (void)info;
    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_OPEN;
    reg.pre = pcb_mask_query;
    g_pcb_reentrant_rc = process_callbacks_register(&reg, &handle);
    return 0;
}

static void pcb_clear(void)
{
    /* Best effort: this helper is called from tests that expect an empty
     * registry, so stale handles are simply unregistered. */
    for (uint32_t h = 1; h < 64u; h++)
        (void)process_callbacks_unregister(h);
    g_pcb_denies = g_pcb_creates = g_pcb_exits = 0;
}

static void proccb_register_unregister(void)
{
    process_callback_registration_t reg;
    uint32_t h1 = 0, h2 = 0;

    pcb_clear();
    KUNIT_EXPECT_EQ(process_callbacks_active(PROCESS_CALLBACK_OPEN), 0u);

    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_OPEN;
    reg.pre = pcb_mask_query;
    reg.owner = "kunit";
    KUNIT_EXPECT_EQ(process_callbacks_register(&reg, &h1), 0);
    KUNIT_ASSERT_TRUE(h1 != 0u);
    KUNIT_EXPECT_EQ(process_callbacks_active(PROCESS_CALLBACK_OPEN), 1u);

    reg.post = pcb_create_seen;
    KUNIT_EXPECT_EQ(process_callbacks_register(&reg, &h2), 0);
    KUNIT_EXPECT_TRUE(h2 != 0u && h2 != h1);
    KUNIT_EXPECT_EQ(process_callbacks_active(PROCESS_CALLBACK_OPEN), 2u);

    KUNIT_EXPECT_EQ(process_callbacks_unregister(h1), 0);
    KUNIT_EXPECT_EQ(process_callbacks_unregister(h2), 0);
    KUNIT_EXPECT_EQ(process_callbacks_active(PROCESS_CALLBACK_OPEN), 0u);

    /* bad input is rejected, not crashed */
    KUNIT_EXPECT_EQ(process_callbacks_register(NULL, &h1), -EINVAL);
    KUNIT_EXPECT_EQ(process_callbacks_register(&reg, NULL), -EINVAL);
    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_OPEN; /* no callbacks */
    KUNIT_EXPECT_EQ(process_callbacks_register(&reg, &h1), -EINVAL);
    KUNIT_EXPECT_EQ(process_callbacks_unregister(0), -EINVAL);
    KUNIT_EXPECT_EQ(process_callbacks_unregister(4242), -ENOENT);
}

static void proccb_table_full(void)
{
    process_callback_registration_t reg;
    uint32_t handles[PROCESS_CALLBACK_MAX];
    uint32_t extra = 0;

    pcb_clear();
    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_OPEN;
    reg.pre = pcb_mask_query;
    for (int i = 0; i < PROCESS_CALLBACK_MAX; i++)
        KUNIT_ASSERT_EQ(process_callbacks_register(&reg, &handles[i]), 0);
    KUNIT_EXPECT_EQ(process_callbacks_register(&reg, &extra), -ENOSPC);
    for (int i = 0; i < PROCESS_CALLBACK_MAX; i++)
        KUNIT_EXPECT_EQ(process_callbacks_unregister(handles[i]), 0);
    KUNIT_EXPECT_EQ(process_callbacks_active(PROCESS_CALLBACK_OPEN), 0u);
}

static void proccb_open_veto(void)
{
    process_callback_registration_t reg;
    uint32_t handle = 0;
    uint32_t access;
    process_t *target = process_get(1); /* idle-0: never the calling thread */

    pcb_clear();
    KUNIT_ASSERT_NOT_NULL(target);

    /* No callbacks: the same open is allowed. */
    access = PROCESS_ACCESS_QUERY;
    KUNIT_EXPECT_EQ(process_callbacks_open(&access, target), 0);

    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_OPEN;
    reg.pre = pcb_deny_query;
    reg.owner = "kunit";
    KUNIT_ASSERT_EQ(process_callbacks_register(&reg, &handle), 0);

    access = PROCESS_ACCESS_QUERY;
    KUNIT_EXPECT_EQ(process_callbacks_open(&access, target), -EACCES);
    KUNIT_EXPECT_EQ(g_pcb_denies, 1u);
    KUNIT_EXPECT_EQ(g_pcb_last_pid, target->pid);

    /* A different access (TERMINATE) is not vetoed by this callback. */
    access = PROCESS_ACCESS_TERMINATE;
    KUNIT_EXPECT_EQ(process_callbacks_open(&access, target), 0);

    /* ... and process_stat() - the syscall path - is actually refused. */
    {
        proc_stat_t st;

        KUNIT_EXPECT_EQ(process_stat(target->pid, &st), -EACCES);
    }

    /* Self-query always works, or a driver could hide the shell's own ps. */
    {
        proc_stat_t st;

        KUNIT_EXPECT_EQ(process_stat(0, &st), 0);
    }

    KUNIT_EXPECT_EQ(process_callbacks_unregister(handle), 0);
    access = PROCESS_ACCESS_QUERY;
    KUNIT_EXPECT_EQ(process_callbacks_open(&access, target), 0);
}

static void proccb_open_narrow(void)
{
    process_callback_registration_t reg;
    uint32_t handle = 0;
    uint32_t access;
    process_t *target = process_get(1);

    pcb_clear();
    KUNIT_ASSERT_NOT_NULL(target);
    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_OPEN;
    reg.pre = pcb_mask_query;
    KUNIT_ASSERT_EQ(process_callbacks_register(&reg, &handle), 0);

    access = PROCESS_ACCESS_QUERY | PROCESS_ACCESS_TERMINATE;
    KUNIT_EXPECT_EQ(process_callbacks_open(&access, target), 0);
    KUNIT_EXPECT_EQ(access & PROCESS_ACCESS_QUERY, 0u);
    KUNIT_EXPECT_TRUE((access & PROCESS_ACCESS_TERMINATE) != 0u);

    /* Everything masked away means the caller has no authority at all. */
    access = PROCESS_ACCESS_QUERY;
    KUNIT_EXPECT_EQ(process_callbacks_open(&access, target), -EACCES);

    KUNIT_EXPECT_EQ(process_callbacks_unregister(handle), 0);
}

static void proccb_create_exit_notified(void)
{
    process_callback_registration_t reg;
    uint32_t handle = 0;
    pid_t tid;

    pcb_clear();
    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_CREATE;
    reg.post = pcb_create_seen;
    reg.owner = "kunit";
    KUNIT_ASSERT_EQ(process_callbacks_register(&reg, &handle), 0);

    tid = kthread_create("pcb-target", kthread_body, (void *)(uintptr_t)0u);
    KUNIT_ASSERT_TRUE(tid > 0);
    KUNIT_EXPECT_TRUE(g_pcb_creates >= 1u);
    KUNIT_EXPECT_EQ(g_pcb_last_pid, tid);
    KUNIT_EXPECT_EQ(kthread_join(tid), 0);
    KUNIT_EXPECT_EQ(process_callbacks_unregister(handle), 0);

    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_EXIT;
    reg.post = pcb_create_seen;
    KUNIT_ASSERT_EQ(process_callbacks_register(&reg, &handle), 0);
    tid = kthread_create("pcb-exit", kthread_body, (void *)(uintptr_t)0u);
    KUNIT_ASSERT_TRUE(tid > 0);
    KUNIT_EXPECT_EQ(kthread_join(tid), 0);
    KUNIT_EXPECT_TRUE(g_pcb_exits >= 1u);
    KUNIT_EXPECT_EQ(process_callbacks_unregister(handle), 0);
}

static void proccb_reentrancy_refused(void)
{
    process_callback_registration_t reg;
    uint32_t handle = 0;
    uint32_t access = PROCESS_ACCESS_QUERY;
    process_t *target = process_get(1);

    pcb_clear();
    g_pcb_reentrant_rc = 0;
    KUNIT_ASSERT_NOT_NULL(target);
    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_OPEN;
    reg.pre = pcb_try_register_inside;
    KUNIT_ASSERT_EQ(process_callbacks_register(&reg, &handle), 0);

    (void)process_callbacks_open(&access, target);
    KUNIT_EXPECT_EQ(g_pcb_reentrant_rc, -EBUSY);
    KUNIT_EXPECT_EQ(process_callbacks_unregister(handle), 0);
}

static void proccb_stats_consistent(void)
{
    process_callback_stats_t before, after;
    process_callback_registration_t reg;
    uint32_t handle = 0;
    uint32_t access = PROCESS_ACCESS_QUERY;
    process_t *target = process_get(1);

    pcb_clear();
    KUNIT_ASSERT_NOT_NULL(target);
    process_callbacks_stats(&before);

    memset(&reg, 0, sizeof(reg));
    reg.type = PROCESS_CALLBACK_OPEN;
    reg.pre = pcb_deny_query;
    KUNIT_ASSERT_EQ(process_callbacks_register(&reg, &handle), 0);
    (void)process_callbacks_open(&access, target);
    process_callbacks_stats(&after);

    KUNIT_EXPECT_TRUE(after.registered > before.registered);
    KUNIT_EXPECT_TRUE(after.notifications > before.notifications);
    KUNIT_EXPECT_TRUE(after.denials > before.denials);
    KUNIT_EXPECT_EQ(process_callbacks_unregister(handle), 0);
}

static const kunit_case_t proccb_cases[] = {
    KUNIT_CASE(proccb_register_unregister),
    KUNIT_CASE(proccb_table_full),
    KUNIT_CASE(proccb_open_veto),
    KUNIT_CASE(proccb_open_narrow),
    KUNIT_CASE(proccb_create_exit_notified),
    KUNIT_CASE(proccb_reentrancy_refused),
    KUNIT_CASE(proccb_stats_consistent),
};
KUNIT_SUITE(proccb, proccb_cases);

static const kunit_case_t wq_cases[] = {
    KUNIT_CASE(wq_order_and_flush),
};
KUNIT_SUITE(wq, wq_cases);

static const kunit_case_t kt_cases[] = {
    KUNIT_CASE(ktimer_oneshot),
    KUNIT_CASE(ktimer_periodic_cancel),
    KUNIT_CASE(ktimer_params_rejected),
    KUNIT_CASE(kthread_create_join),
    KUNIT_CASE(kshell_exec_basics),
};
KUNIT_SUITE(ktimer, kt_cases);

/* ---- suites ------------------------------------------------------------- */

static const kunit_case_t heap_cases[] = {
    KUNIT_CASE(heap_zalloc_zeroes),
    KUNIT_CASE(heap_realloc_preserves),
    KUNIT_CASE(heap_strdup),
    KUNIT_CASE(heap_calloc_overflow),
    KUNIT_CASE(heap_poison_and_redzone),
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
    KUNIT_CASE(vmm_protect_revokes_write),
    KUNIT_CASE(vmm_unmap_bumps_tlb_gen),
    KUNIT_CASE(vmm_identity_map_mmio),
};
KUNIT_SUITE(vmm, vmm_cases);

static const kunit_case_t mm_cases[] = {    KUNIT_CASE(mm_readonly_fault_not_writable),
    KUNIT_CASE(mm_protect_demotes_mapping),
    KUNIT_CASE(mm_stack_overflow_reports),
};
KUNIT_SUITE(mm, mm_cases);

static const kunit_case_t kstack_cases[] = {
    KUNIT_CASE(kstack_canary_detects_overflow),
};
KUNIT_SUITE(kstack, kstack_cases);

static const kunit_case_t sched_cases[] = {
    KUNIT_CASE(sched_priority_clamp),
    KUNIT_CASE(sched_tick_params),
    KUNIT_CASE(sched_stats_consistency),
};
KUNIT_SUITE(sched, sched_cases);

extern const kunit_suite_t kunit_suite_heap;
extern const kunit_suite_t kunit_suite_fmt;
extern const kunit_suite_t kunit_suite_irq;
extern const kunit_suite_t kunit_suite_event;
extern const kunit_suite_t kunit_suite_time;
extern const kunit_suite_t kunit_suite_vmm;
extern const kunit_suite_t kunit_suite_mm;
extern const kunit_suite_t kunit_suite_kstack;
extern const kunit_suite_t kunit_suite_sched;

const kunit_suite_t kunit_suites[] = {
    { "heap", heap_cases, (uint32_t)(sizeof(heap_cases) / sizeof(heap_cases[0])) },
    { "fmt", fmt_cases, (uint32_t)(sizeof(fmt_cases) / sizeof(fmt_cases[0])) },
    { "irq", irq_cases, (uint32_t)(sizeof(irq_cases) / sizeof(irq_cases[0])) },
    { "event", event_cases,
      (uint32_t)(sizeof(event_cases) / sizeof(event_cases[0])) },
    { "time", time_cases, (uint32_t)(sizeof(time_cases) / sizeof(time_cases[0])) },
    { "vmm", vmm_cases, (uint32_t)(sizeof(vmm_cases) / sizeof(vmm_cases[0])) },
    { "mm", mm_cases, (uint32_t)(sizeof(mm_cases) / sizeof(mm_cases[0])) },
    { "kstack", kstack_cases,
      (uint32_t)(sizeof(kstack_cases) / sizeof(kstack_cases[0])) },
    { "sched", sched_cases,
      (uint32_t)(sizeof(sched_cases) / sizeof(sched_cases[0])) },
    { "ktimer", kt_cases,
      (uint32_t)(sizeof(kt_cases) / sizeof(kt_cases[0])) },
    { "wq", wq_cases, (uint32_t)(sizeof(wq_cases) / sizeof(wq_cases[0])) },
    { "proccb", proccb_cases,
      (uint32_t)(sizeof(proccb_cases) / sizeof(proccb_cases[0])) },
    { NULL, NULL, 0 },
};
