#include <kernel/scheduler.h>
#include <kernel/process.h>
#include <kernel/service.h>
#include <kernel/spinlock.h>
#include <kernel/smp.h>
#include <kernel/string.h>
#include <kernel/sync.h>
#include <kernel/errno.h>
#include <kernel/log.h>
#include <kernel/vmm.h>
#include <kernel/kshell.h>
#include <arch/x86/gdt.h>
#include <arch/x86/irq.h>
#include <arch/x86/cpu.h>
#include <arch/x86/lapic.h>
#include <drivers/driver.h>

static int proc_runnable(process_t *p, uint64_t now);
static int has_runnable_apps_locked(void);

/*
 * Per-CPU round-robin over OS threads.
 *
 * Model:
 *   - cpu_t / logical id  = HW thread (core or SMT sibling): shared ALU/FPU/cache
 *   - process_t           = OS thread: private kstack + callee-saved frame
 * Scheduler maps Ready OS threads onto the calling logical CPU. Same-app
 * threads (process group) soft-pack onto one home_cpu when possible.
 */

static cpu_context_t bootstrap_ctx[CPU_MAX];
static uint8_t bootstrap_fpu[CPU_MAX][CPU_FPU_AREA_SIZE] __attribute__((aligned(16)));
static uint64_t g_switch_ticks;
static spinlock_t g_sched_lock;
static volatile int g_sched_active;
static uint32_t g_slice_left[CPU_MAX];
/* Set by timer preempt path so schedule() prefers another Ready thread. */
static int g_prefer_other[CPU_MAX];

static uint32_t g_tick_us = SCHED_TICK_US_DEFAULT;
static uint32_t g_thread_life_us = SCHED_THREAD_LIFE_US_DEFAULT;

/* Live counters (T2.4). Plain uint64_t increments under g_sched_lock. */
static uint64_t g_ctx_switches;
static uint64_t g_ticks_seen;
static uint32_t g_ready_peak;
static uint32_t g_sleep_peak;
/* Scan accounting for the O(runnable) claim: one rebuild costs PROC_MAX slot
 * checks, vs PROC_MAX on *every* tick in the old scheduler. */
static uint32_t g_ready_rebuilds;
static uint64_t g_slot_scans;

static void sched_bind_as(process_t *from, process_t *to, int cpu);

/*
 * Runnable / sleeping index (FAZ 2 / T2.1-T2.2).
 *
 * The process table is a flat PROC_MAX (8192) array, so the old scheduler
 * scanned all of it on every tick, every pick and every wake - O(8192) with a
 * handful of real threads. These two arrays are a CACHE of the table:
 *
 *   g_ready[]  READY/RUNNING, non-idle threads (pick/has_waiting use this)
 *   g_sleep[]  SUSPENDED threads with a deadline, sorted by wake_tick
 *
 * Any state change calls scheduler_ready_dirty(); the next scheduler entry
 * rebuilds both arrays in one pass. Nothing here is authoritative - it is
 * derived state, so a lost invalidation costs a delayed pick, never a wrong
 * one, and kunit can rebuild+compare.
 */
static process_t *g_ready[PROC_MAX];
static uint32_t   g_ready_n;
static int        g_sleep[PROC_MAX];
static uint32_t   g_sleep_n;
static volatile uint32_t g_index_dirty = 1;

void scheduler_ready_dirty(void)
{
    g_index_dirty = 1;
}

static void index_rebuild_locked(void)
{
    process_t **table = process_table();
    uint64_t now = irq_timer_ticks();

    g_ready_n = 0;
    g_sleep_n = 0;
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = table[i];
        uint32_t ins;

        if (!p || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE)
            continue;
        if (!p->is_idle && proc_runnable(p, now)) {
            if (g_ready_n < PROC_MAX)
                g_ready[g_ready_n++] = p;
            continue;
        }
        /* Timed suspensions go into a wake_tick-sorted list; event-only waits
         * (wake_tick == ~0) are woken by their event, not by the clock. */
        if (p->state == PROC_SUSPENDED && p->wake_tick != ~(uint64_t)0) {
            if (g_sleep_n >= PROC_MAX)
                continue;
            ins = g_sleep_n;
            while (ins > 0) {
                process_t *prev = table[g_sleep[ins - 1]];
                if (!prev || prev->wake_tick <= p->wake_tick)
                    break;
                g_sleep[ins] = g_sleep[ins - 1];
                ins--;
            }
            g_sleep[ins] = p->slot;
            g_sleep_n++;
        }
    }
    g_index_dirty = 0;
    g_ready_rebuilds++;
    g_slot_scans += PROC_MAX;
}

static void index_sync_locked(void)
{
    if (g_index_dirty)
        index_rebuild_locked();
    if (g_ready_n > g_ready_peak)
        g_ready_peak = g_ready_n;
    if (g_sleep_n > g_sleep_peak)
        g_sleep_peak = g_sleep_n;
}

void scheduler_ready_dirty(void);

static uint32_t life_ticks_from(uint32_t tick_us, uint32_t life_us)
{
    uint32_t t;

    if (tick_us == 0)
        tick_us = SCHED_TICK_US_DEFAULT;
    if (life_us == 0)
        life_us = SCHED_THREAD_LIFE_US_DEFAULT;
    t = life_us / tick_us;
    if (t < 1)
        t = 1;
    if (t > 100000)
        t = 100000;
    return t;
}

void scheduler_stats(sched_stats_t *out)
{
    if (!out)
        return;
    out->ctx_switches = g_ctx_switches;
    out->ticks = g_ticks_seen;
    out->runnable = g_ready_n;
    out->ready_peak = g_ready_peak;
    out->sleeping = g_sleep_n;
    out->tick_us = g_tick_us ? g_tick_us : SCHED_TICK_US_DEFAULT;
    out->ready_rebuilds = g_ready_rebuilds;
    out->slot_scans = g_slot_scans;
}

int scheduler_idle_cpu_hint(process_t *p)
{
    int home = -1;

    if (p && !p->is_idle)
        home = p->home_cpu;
    if (home >= 0 && home < cpu_count()) {
        struct cpu *c = cpu_get(home);
        if (c && c->online && (!c->current || c->current->is_idle))
            return home;
    }
    for (int i = 0; i < cpu_count(); i++) {
        struct cpu *c = cpu_get(i);
        if (!c || !c->online)
            continue;
        if (!c->current || c->current->is_idle)
            return i;
    }
    return -1;
}

void scheduler_kick_cpu(int cpu)
{
    struct cpu *c;

    if (cpu < 0 || cpu >= cpu_count() || cpu == cpu_id())
        return;
    c = cpu_get(cpu);
    if (!c || !c->online)
        return;
    lapic_send_ipi(c->apic_id, LAPIC_IPI_VECTOR);
}

uint32_t scheduler_tick_us(void)
{
    return g_tick_us;
}

uint32_t scheduler_thread_life_us(void)
{
    return g_thread_life_us;
}

uint32_t scheduler_life_ticks(void)
{
    return life_ticks_from(g_tick_us, g_thread_life_us);
}

void scheduler_get_params(sched_params_t *out)
{
    if (!out)
        return;
    out->tick_us = g_tick_us;
    out->thread_life_us = g_thread_life_us;
    out->life_ticks = scheduler_life_ticks();
    out->cpu_count = (uint32_t)smp_cpu_count();
    out->threads_max = (uint32_t)process_threads_max();
}

long scheduler_set_params(uint32_t tick_us, uint32_t thread_life_us)
{
    uint32_t new_tick = g_tick_us;
    uint32_t new_life = g_thread_life_us;
    int cpu;

    if (tick_us != 0) {
        if (tick_us < 500u || tick_us > 100000u)
            return -EINVAL;
        new_tick = irq_timer_set_period_us(tick_us);
    }
    if (thread_life_us != 0) {
        if (thread_life_us < 1000u || thread_life_us > 10000000u)
            return -EINVAL;
        new_life = thread_life_us;
    }

    g_tick_us = new_tick;
    g_thread_life_us = new_life;

    for (cpu = 0; cpu < CPU_MAX; cpu++)
        g_slice_left[cpu] = scheduler_life_ticks();
    return 0;
}

static int proc_runnable(process_t *p, uint64_t now)
{
    if (!p || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE)
        return 0;
    if (p->state == PROC_SUSPENDED) {
        if (p->wake_tick == ~(uint64_t)0)
            return 0;
        return p->wake_tick <= now;
    }
    return p->state == PROC_READY || p->state == PROC_RUNNING;
}

static int proc_can_run_on(process_t *p, int cpu, process_t *cur)
{
    if (!p)
        return 0;
    if (p->is_idle && p->cpu_affinity >= 0 && p->cpu_affinity != cpu)
        return 0;
    /* One OS thread runs on at most one logical CPU at a time. */
    if (p->state == PROC_RUNNING && p != cur)
        return 0;
    if (p->cpu_affinity >= 0 && p->cpu_affinity != cpu && !p->is_idle)
        return 0;
    return 1;
}

/* Logical CPUs that share a physical core (SMT siblings). */
static int same_hw_core(int cpu_a, int cpu_b)
{
    cpu_t *a, *b;

    if (cpu_a < 0 || cpu_b < 0)
        return 0;
    if (cpu_a == cpu_b)
        return 1;
    a = cpu_get(cpu_a);
    b = cpu_get(cpu_b);
    if (!a || !b)
        return 0;
    return a->package == b->package && a->core == b->core;
}

static process_t *app_leader(process_t *p)
{
    return process_leader(p);
}

/* Soft home for the process group (stored on the leader). */
static int app_home_cpu(process_t *p)
{
    process_t *lead = app_leader(p);
    if (!lead)
        return -1;
    return lead->home_cpu;
}

/* True if another OS thread of the same app is (or was) on this core. */
static int app_packed_on_cpu(process_t *p, int cpu)
{
    process_t *lead = app_leader(p);
    process_t **table;
    int home;

    if (!lead || lead->is_idle)
        return 0;
    home = lead->home_cpu;
    if (home >= 0 && same_hw_core(home, cpu))
        return 1;

    table = process_table();
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *th = table[i];
        if (!th || th->is_idle || th->state == PROC_UNUSED || th->state == PROC_ZOMBIE)
            continue;
        if (app_leader(th) != lead)
            continue;
        if (th->cpu >= 0 && same_hw_core(th->cpu, cpu))
            return 1;
    }
    return 0;
}

/*
 * Pick score (higher wins): place OS thread on this logical CPU.
 *   stickiness → same-app core pack → fairness (older last_run).
 */
static int pick_score(process_t *p, int cpu)
{
    int prio = p->priority;
    int score;
    int home;

    /* Priority is the dominant term: a thread at PROC_PRIO_MAX outranks the
     * best possible locality score of one at the default. */
    if (prio < PROC_PRIO_MIN)
        prio = PROC_PRIO_MIN;
    if (prio > PROC_PRIO_MAX)
        prio = PROC_PRIO_MAX;
    score = (prio - PROC_PRIO_DEF) * 400;

    if (p->cpu == cpu)
        score += 100;
    else if (p->cpu >= 0 && same_hw_core(p->cpu, cpu))
        score += 80;

    home = app_home_cpu(p);
    if (home < 0)
        score += 30; /* unbound app: free to claim this CPU as home */
    else if (same_hw_core(home, cpu))
        score += 60;
    else
        score -= 40; /* prefer CPUs near the app's home core */

    if (app_packed_on_cpu(p, cpu))
        score += 50;

    /* Age: fewer recent ticks → slightly higher (fair share). */
    if (p->last_run_tick < 0xFFFFFFFFu)
        score += (int)(0xFFu - (p->last_run_tick & 0xFFu));

    /* A thread that was woken while this CPU sat idle should land here: no
     * cross-CPU migration, no second kick. */
    if (p->wake_cpu == cpu)
        score += 200;

    return score;
}

/* True if a different Ready (waiting) thread could run on this CPU. */
static int has_waiting_ready(process_t *cur, int cpu)
{
    uint64_t now = irq_timer_ticks();

    index_sync_locked();
    for (uint32_t i = 0; i < g_ready_n; i++) {
        process_t *p = g_ready[i];

        if (!p || p->is_idle || p == cur)
            continue;
        if (!proc_can_run_on(p, cpu, cur))
            continue;
        if (p->state == PROC_READY)
            return 1;
        /* A timed suspension whose deadline passed will be woken on pick. */
        if (p->state == PROC_SUSPENDED && p->wake_tick != ~(uint64_t)0 &&
            p->wake_tick <= now)
            return 1;
    }
    return 0;
}

/*
 * Dynamic pick: soft stickiness + same-app core pack + fair last_run → idle.
 * When prefer_other is set (timeslice preempt), skip cur if another Ready waits.
 */
static process_t *pick_next(process_t *cur, int cpu, int prefer_other)
{
    uint64_t now = irq_timer_ticks();
    process_t *best = NULL;
    process_t *fallback_idle = NULL;
    int best_score = -0x7FFFFFFF;

    /*
     * Work only over the derived ready list (state changes invalidate it), not
     * over all PROC_MAX slots. Idle threads are kept out of g_ready and are
     * offered separately as a fallback.
     */
    index_sync_locked();
    for (uint32_t i = 0; i < g_ready_n; i++) {
        process_t *p = g_ready[i];
        int score;

        if (!p || p->is_idle)
            continue;
        if (!proc_runnable(p, now) || !proc_can_run_on(p, cpu, cur))
            continue;
        if (prefer_other && p == cur)
            continue;

        score = pick_score(p, cpu);
        if (!best || score > best_score ||
            (score == best_score && p->last_run_tick < best->last_run_tick)) {
            best = p;
            best_score = score;
        }
    }

    if (best)
        return best;

    /* Nothing else runnable: keep cur, else hand over the idle thread. */
    if (cur && !cur->is_idle && proc_runnable(cur, now) &&
        proc_can_run_on(cur, cpu, cur))
        return cur;

    {
        process_t **table = process_table();
        for (int i = 0; i < PROC_MAX; i++) {
            process_t *p = table[i];
            if (!p || !p->is_idle)
                continue;
            if (proc_can_run_on(p, cpu, cur)) {
                fallback_idle = p;
                break;
            }
        }
    }
    return fallback_idle;
}

static void assign_home_cpu(process_t *p, int cpu)
{
    process_t *lead = app_leader(p);

    if (!lead || lead->is_idle)
        return;
    if (lead->home_cpu < 0)
        lead->home_cpu = cpu;
}

static void idle_halt(void)
{
    for (;;) {
        __asm__ volatile("sti; hlt" ::: "memory");
        if (cpu_id() == 0) {
            drivers_poll();
            /* Console mode: the shell is polled here, on the idle thread's
             * stable stack - it must not depend on kernel threads existing. */
            kshell_poll();
        }
        if (scheduler_has_runnable_apps())
            break;
    }
}

static void idle_thread(void)
{
    for (;;) {
        if (scheduler_has_runnable_apps()) {
            schedule();
            continue;
        }
        idle_halt();
        schedule();
    }
}

int scheduler_create_idle_for_cpu(cpu_t *c)
{
    pid_t pid;
    process_t *idle;
    char name[12];

    if (!c)
        return -1;

    name[0] = 'i';
    name[1] = 'd';
    name[2] = 'l';
    name[3] = 'e';
    name[4] = '-';
    name[5] = (char)('0' + (c->id % 10));
    name[6] = '\0';

    pid = process_create(name, idle_thread);
    if (pid <= 0)
        return -1;
    idle = process_get(pid);
    if (!idle)
        return -1;
    idle->is_idle = 1;
    idle->cpu_affinity = c->id;
    c->idle = idle;
    return 0;
}

void scheduler_init(void)
{
    cpu_t *bsp = cpu_get(0);
    uint32_t life;
    uint32_t cr3;
    int i;

    spin_init(&g_sched_lock);
    memset(bootstrap_ctx, 0, sizeof(bootstrap_ctx));
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    for (i = 0; i < CPU_MAX; i++) {
        memset(bootstrap_fpu[i], 0, CPU_FPU_AREA_SIZE);
        __asm__ volatile("fninit; fxsave %0"
                         : "=m"(bootstrap_fpu[i])
                         :
                         : "memory");
        bootstrap_ctx[i].fpu_area = bootstrap_fpu[i];
        bootstrap_ctx[i].cr3 = cr3;
    }
    g_switch_ticks = 0;
    g_sched_active = 0;
    g_tick_us = irq_timer_period_us();
    if (g_tick_us == 0)
        g_tick_us = SCHED_TICK_US_DEFAULT;
    g_thread_life_us = SCHED_THREAD_LIFE_US_DEFAULT;
    life = scheduler_life_ticks();
    for (i = 0; i < CPU_MAX; i++) {
        g_slice_left[i] = life;
        g_prefer_other[i] = 0;
    }

    if (!bsp)
        bsp = cpu_current();
    (void)scheduler_create_idle_for_cpu(bsp);
}

void scheduler_unlock_new_thread(void)
{
    spin_unlock(&g_sched_lock);
    __asm__ volatile("sti" ::: "memory");
}

void scheduler_wake_sleepers(uint64_t now)
{
    process_t **table = process_table();
    uint32_t flags = spin_lock_irqsave(&g_sched_lock);
    uint32_t woken = 0;
    uint32_t i;

    /*
     * Only the deadline-sorted list is considered, and only its head can be
     * due: the old version scanned all PROC_MAX slots every tick.
     */
    index_sync_locked();
    i = 0;
    while (i < g_sleep_n) {
        int slot = g_sleep[i];
        process_t *p = (slot >= 0 && slot < PROC_MAX) ? table[slot] : NULL;

        if (!p || p->state != PROC_SUSPENDED || p->wake_tick == ~(uint64_t)0) {
            i++; /* stale entry: drop it from the list */
            for (uint32_t j = i; j < g_sleep_n; j++)
                g_sleep[j - 1] = g_sleep[j];
            g_sleep_n--;
            i--;
            continue;
        }
        if (p->wake_tick > now)
            break; /* sorted: nothing after this is due either */
        process_wake(p);
        woken++;
        /* process_wake() marks the index dirty; rebuild below. */
        index_rebuild_locked();
        i = 0;
    }
    if (woken)
        g_index_dirty = 1;

    spin_unlock_irqrestore(&g_sched_lock, flags);
}

void schedule(void)
{
    process_t *cur;
    process_t *next;
    int cpu;
    int prefer;
    cpu_context_t *old_ctx;
    uint32_t flags;
    uint64_t now;

    if (!g_sched_active)
        return;

    cpu = cpu_id();

    process_reap_graveyard();
    service_reap_dead();

    cur = process_current();
    if (cur && cur->kill_pending && !cur->is_idle) {
        if (cur->group)
            process_thread_exit(cur->exit_code ? cur->exit_code : 137);
        else
            process_exit(137);
        return;
    }

    flags = spin_lock_irqsave(&g_sched_lock);
    cur = process_current();

    prefer = 0;
    if (cpu >= 0 && cpu < CPU_MAX) {
        prefer = g_prefer_other[cpu];
        g_prefer_other[cpu] = 0;
    }

    next = pick_next(cur, cpu, prefer);

    if (!next || (next->is_idle && !has_runnable_apps_locked())) {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        idle_halt();
        flags = spin_lock_irqsave(&g_sched_lock);
        cur = process_current();
        next = pick_next(cur, cpu, 0);
    }

    if (!next) {
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return;
    }

    /* Timed suspend may be picked before wake_sleepers; clear wait metadata. */
    if (next->state == PROC_SUSPENDED)
        process_wake(next);

    if (cur && cur->state == PROC_RUNNING)
        cur->state = PROC_READY;

    now = irq_timer_ticks();
    next->state = PROC_RUNNING;
    next->cpu = cpu;
    next->last_run_tick = now;
    next->wake_cpu = -1; /* hint consumed: the thread is on a CPU now */
    g_index_dirty = 1;
    assign_home_cpu(next, cpu);

    if (cpu >= 0 && cpu < CPU_MAX && next != cur)
        g_slice_left[cpu] = scheduler_life_ticks();

    if (cur == next) {
        process_set_current(next);
        gdt_set_kernel_stack(next->kstack_top);
        spin_unlock_irqrestore(&g_sched_lock, flags);
        return;
    }

    if (cur && !cur->is_idle)
        g_switch_ticks++;

    g_ctx_switches++;

    process_set_current(next);
    gdt_set_kernel_stack(next->kstack_top);

    old_ctx = (cur) ? &cur->ctx : &bootstrap_ctx[cpu];

    /* Tell the TLB shootdown machinery which CPUs hold this address space. */
    sched_bind_as(cur, next, cpu);

    /*
     * Kick idle APs when Ready OS threads can run elsewhere (no hard pin to
     * this CPU). Same-app soft home still allows other CPUs as fallback.
     */
    {
        process_t **table = process_table();
        int kick = 0;
        for (int i = 0; i < PROC_MAX; i++) {
            process_t *p = table[i];
            if (!p || p->is_idle || p->state != PROC_READY)
                continue;
            if (p->cpu_affinity < 0 || p->cpu_affinity != cpu) {
                kick = 1;
                break;
            }
        }
        if (kick)
            smp_kick_idle_cpus();
    }

    /* PRE: g_sched_lock + IRQs off — playbook contract. */
    if (next->kstack_base && next->kstack_top) {
        if (next->ctx.esp < (uint32_t)(uintptr_t)next->kstack_base ||
            next->ctx.esp > next->kstack_top) {
            kerr("[sched] BAD CTX esp=0x%x base=0x%x top=0x%x tid=%u name=%s\n",
                 next->ctx.esp, (uint32_t)(uintptr_t)next->kstack_base,
                 next->kstack_top, (uint32_t)next->tid, next->name);
        }
    }
    context_switch_locked(old_ctx, &next->ctx);
    spin_unlock_irqrestore(&g_sched_lock, flags);
}

/* Address space behind an OS thread, or NULL for kernel-only threads. The
 * kernel identity map is global, so it is never tracked for shootdowns. */
static addrspace_t *proc_as(process_t *p)
{
    process_t *lead;

    if (!p || p->is_idle)
        return NULL;
    lead = process_leader(p);
    return lead ? lead->as : NULL;
}

static void sched_bind_as(process_t *from, process_t *to, int cpu)
{
    addrspace_t *old_as = proc_as(from);
    addrspace_t *new_as = proc_as(to);

    if (old_as == new_as)
        return;
    if (old_as)
        vmm_unbind_cpu(old_as, cpu);
    if (new_as)
        vmm_bind_cpu(new_as, cpu);
}

void scheduler_on_exit(process_t *p)
{
    (void)p;
}

void scheduler_on_timer(void)
{
    process_t *cur;
    int cpu;
    uint32_t life;

    if (!g_sched_active)
        return;

    cur = process_current();
    cpu = cpu_id();
    life = scheduler_life_ticks();
    g_ticks_seen++;

    /*
     * Safety net: even if some state write forgot scheduler_ready_dirty(),
     * the derived index is refreshed at least every 64 ticks (~224 ms).
     */
    if ((g_ticks_seen & 63u) == 0)
        g_index_dirty = 1;

    /* Periodic cost report (boot with loglevel=3 to see it): proves the
     * O(runnable) claim - scans per tick is what the old code paid always. */
    if ((g_ticks_seen & 1023u) == 0 && cpu == 0) {
        kdbg("[sched] ticks=%u switches=%u rebuilds=%u scans=%u runnable=%u "
             "sleeping=%u ticks_us=%u\n",
             (uint32_t)g_ticks_seen, (uint32_t)g_ctx_switches, g_ready_rebuilds,
             (uint32_t)g_slot_scans, g_ready_n, g_sleep_n, g_tick_us);
    }

    if (cur && !cur->is_idle && cur->state == PROC_RUNNING)
        process_account_tick(cur);

    /* Kernel stack canary + ESP bounds: once per tick, per running thread. */
    if (cur && !cur->is_idle && process_kstack_ok(cur) != 0)
        process_kstack_report(cur, "tick");

    if (cpu < 0 || cpu >= CPU_MAX)
        return;

    /*
     * Idle CPU with Ready work → pick it up. Do not preempt a Running
     * thread just because input arrived or an interrupt fired.
     */
    if (!cur || cur->is_idle || cur->state != PROC_RUNNING) {
        if (scheduler_has_runnable_apps())
            schedule();
        return;
    }

    /* Ensure slice is armed (e.g. after first switch onto this CPU). */
    if (g_slice_left[cpu] == 0)
        g_slice_left[cpu] = life;

    if (g_slice_left[cpu] > 0)
        g_slice_left[cpu]--;

    if (g_slice_left[cpu] > 0)
        return;

    /*
     * Life expired. Switch only if another Ready thread is waiting;
     * otherwise refresh slice and keep the same thread untouched.
     */
    if (has_waiting_ready(cur, cpu)) {
        g_slice_left[cpu] = life;
        g_prefer_other[cpu] = 1;
        schedule();
        return;
    }

    g_slice_left[cpu] = life;
}

int scheduler_current_is_idle(void)
{
    process_t *cur = process_current();
    return cur && cur->is_idle;
}

/* Caller already holds g_sched_lock (spinlocks are not recursive). */
static int has_runnable_apps_locked(void)
{
    int cpu = cpu_id();
    process_t *cur = process_current();

    index_sync_locked();
    for (uint32_t i = 0; i < g_ready_n; i++) {
        process_t *p = g_ready[i];
        if (!p || p->is_idle)
            continue;
        if (proc_can_run_on(p, cpu, cur))
            return 1;
    }
    return 0;
}

int scheduler_has_runnable_apps(void)
{
    uint32_t flags;
    int found;

    /* Derived index: O(runnable), not O(PROC_MAX) - idle loops call this
     * constantly on an otherwise empty machine. */
    flags = spin_lock_irqsave(&g_sched_lock);
    found = has_runnable_apps_locked();
    spin_unlock_irqrestore(&g_sched_lock, flags);
    return found;
}

uint64_t scheduler_tick_count(void)
{
    return irq_timer_ticks();
}

uint64_t scheduler_idle_ticks(void)
{
    return irq_idle_ticks();
}

void scheduler_start(void)
{
    uint32_t life;
    int i;

    __asm__ volatile("" ::: "memory");
    g_tick_us = irq_timer_period_us();
    if (g_tick_us == 0)
        g_tick_us = SCHED_TICK_US_DEFAULT;
    life = scheduler_life_ticks();
    for (i = 0; i < CPU_MAX; i++)
        g_slice_left[i] = life;
    g_sched_active = 1;
    smp_start_scheduling();
    process_set_current(NULL);
    schedule();
    for (;;)
        idle_halt();
}
