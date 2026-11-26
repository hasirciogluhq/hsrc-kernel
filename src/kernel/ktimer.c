#include <kernel/ktimer.h>

#include <kernel/errno.h>
#include <kernel/klock.h>
#include <kernel/log.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/string.h>
#include <kernel/sync.h>
#include <arch/x86/cpu.h>
#include <arch/x86/irq.h>

/*
 * Timers are tick-based: the kernel already has a periodic tick
 * (scheduler_tick_us, 500us..100ms), and "fire on the next tick at or after
 * the deadline" is honest for everything we do today. Microsecond precision
 * would need a second, one-shot hardware timer - not worth it yet.
 */

typedef struct ktimer_slot {
    int        used;
    int        id;
    int        periodic;
    uint64_t   deadline;  /* tick */
    uint32_t   period_ticks;
    ktimer_fn_t fn;
    void      *arg;
} ktimer_slot_t;

static ktimer_slot_t g_timers[KTIMER_MAX];
static int      g_next_timer_id = 1;
static uint32_t g_fired;
static spinlock_t g_timer_lock;

void ktimer_init(void)
{
    spin_init(&g_timer_lock);
    memset(g_timers, 0, sizeof(g_timers));
    g_next_timer_id = 1;
    g_fired = 0;
}

/*
 * Sleep for n ticks.
 *
 * process_suspend() alone only marks the thread SUSPENDED - it returns
 * immediately and the thread keeps running until the next timer tick. Every
 * caller here wants "block properly", so the pair is suspend + schedule, the
 * same sequence kevent_wait() uses.
 */
static void sleep_ticks(uint32_t n)
{
    if (n == 0)
        n = 1;
    process_block(irq_timer_ticks() + n);
    schedule();
}

static uint32_t us_to_ticks(uint32_t us)
{
    uint32_t tick = scheduler_tick_us();

    if (!tick)
        tick = 3500u;
    uint32_t t = us / tick;
    if (t == 0)
        t = 1;
    return t;
}

static int timer_add(uint32_t delay_us, uint32_t period_us, ktimer_fn_t fn,
                     void *arg)
{
    uint32_t flags;
    int slot = -1;
    uint32_t ticks;

    if (!fn || delay_us == 0)
        return -EINVAL;
    ticks = us_to_ticks(delay_us);

    flags = spin_lock_irqsave(&g_timer_lock);
    for (int i = 0; i < KTIMER_MAX; i++) {
        if (!g_timers[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&g_timer_lock, flags);
        return -EAGAIN;
    }
    g_timers[slot].used = 1;
    g_timers[slot].id = g_next_timer_id++;
    g_timers[slot].periodic = period_us ? 1 : 0;
    g_timers[slot].deadline = irq_timer_ticks() + ticks;
    g_timers[slot].period_ticks = period_us ? us_to_ticks(period_us) : 0;
    g_timers[slot].fn = fn;
    g_timers[slot].arg = arg;
    spin_unlock_irqrestore(&g_timer_lock, flags);
    return g_timers[slot].id;
}

int ktimer_start(uint32_t delay_us, ktimer_fn_t fn, void *arg)
{
    return timer_add(delay_us, 0, fn, arg);
}

int ktimer_start_periodic(uint32_t period_us, ktimer_fn_t fn, void *arg)
{
    if (period_us == 0)
        return -EINVAL;
    return timer_add(period_us, period_us, fn, arg);
}

int ktimer_cancel(int id)
{
    uint32_t flags = spin_lock_irqsave(&g_timer_lock);
    int rc = -ENOENT;

    for (int i = 0; i < KTIMER_MAX; i++) {
        if (g_timers[i].used && g_timers[i].id == id) {
            memset(&g_timers[i], 0, sizeof(g_timers[i]));
            rc = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&g_timer_lock, flags);
    return rc;
}

uint32_t ktimer_pending(void)
{
    uint32_t flags = spin_lock_irqsave(&g_timer_lock);
    uint32_t n = 0;

    for (int i = 0; i < KTIMER_MAX; i++) {
        if (g_timers[i].used)
            n++;
    }
    spin_unlock_irqrestore(&g_timer_lock, flags);
    return n;
}

uint32_t ktimer_fired_count(void)
{
    return g_fired;
}

/*
 * Timer IRQ path. Runs with interrupts off: collect the due callbacks, mark
 * periodic ones re-armed, then call them with the lock dropped (a callback may
 * submit to the workqueue, which takes its own lock).
 */
void ktimer_on_tick(void)
{
    ktimer_fn_t due_fn[KTIMER_MAX];
    void *due_arg[KTIMER_MAX];
    int n = 0;
    uint64_t now = irq_timer_ticks();
    uint32_t flags = spin_lock_irqsave(&g_timer_lock);

    for (int i = 0; i < KTIMER_MAX; i++) {
        ktimer_slot_t *t = &g_timers[i];

        if (!t->used || t->deadline > now)
            continue;
        due_fn[n] = t->fn;
        due_arg[n] = t->arg;
        n++;
        g_fired++;
        if (t->periodic) {
            t->deadline = now + (t->period_ticks ? t->period_ticks : 1u);
        } else {
            memset(t, 0, sizeof(*t));
        }
    }
    spin_unlock_irqrestore(&g_timer_lock, flags);

    if (n)
        kdbg("[ktimer] fired n=%d pending=%u now=%u\n", n, ktimer_pending(), (uint32_t)now);
    for (int i = 0; i < n; i++)
        due_fn[i](due_arg[i]);
}

/* ---- workqueue ---------------------------------------------------------- */

typedef struct work_item {
    work_fn_t fn;
    void     *arg;
} work_item_t;

static work_item_t g_work[WORKQUEUE_MAX];
static uint32_t    g_work_head;
static uint32_t    g_work_tail;
static uint32_t    g_work_count;
static spinlock_t  g_work_lock;
static int         g_work_event = -1;
static pid_t       g_worker_tid;

static void workqueue_worker(void *arg)
{
    (void)arg;

    for (;;) {
        work_fn_t fn = NULL;
        void *fn_arg = NULL;
        uint32_t flags;

        flags = spin_lock_irqsave(&g_work_lock);
        if (g_work_count > 0) {
            fn = g_work[g_work_head].fn;
            fn_arg = g_work[g_work_head].arg;
            g_work_head = (g_work_head + 1u) % WORKQUEUE_MAX;
            g_work_count--;
        }
        spin_unlock_irqrestore(&g_work_lock, flags);

        if (fn) {
            fn(fn_arg);
            continue;
        }
        /* Nothing to do: sleep until submit() signals the event. */
        if (g_work_event >= 0) {
            (void)kevent_wait(g_work_event, -1);
        } else {
            process_block(irq_timer_ticks() + 1u);
            schedule();
        }
    }
}

void workqueue_init(void)
{
    spin_init(&g_work_lock);
    g_work_head = g_work_tail = g_work_count = 0;
    g_work_event = kevent_create();
    if (g_worker_tid <= 0)
        g_worker_tid = kthread_create("kworker", workqueue_worker, NULL);
    if (g_worker_tid <= 0)
        kerr("[wq] worker thread could not start\n");
}

int workqueue_submit(work_fn_t fn, void *arg)
{
    uint32_t flags;
    int rc = 0;

    if (!fn)
        return -EINVAL;
    flags = spin_lock_irqsave(&g_work_lock);
    if (g_work_count >= WORKQUEUE_MAX) {
        rc = -EAGAIN;
    } else {
        g_work[g_work_tail].fn = fn;
        g_work[g_work_tail].arg = arg;
        g_work_tail = (g_work_tail + 1u) % WORKQUEUE_MAX;
        g_work_count++;
    }
    spin_unlock_irqrestore(&g_work_lock, flags);

    if (rc == 0 && g_work_event >= 0)
        (void)kevent_signal(g_work_event);
    return rc;
}

uint32_t workqueue_pending(void)
{
    uint32_t flags = spin_lock_irqsave(&g_work_lock);
    uint32_t n = g_work_count;

    spin_unlock_irqrestore(&g_work_lock, flags);
    return n;
}

int workqueue_flush(uint32_t timeout_ms)
{
    uint64_t end = irq_timer_ticks() + us_to_ticks(timeout_ms * 1000u);

    while (workqueue_pending() > 0) {
        if (irq_timer_ticks() > end)
            return -ETIMEDOUT;
        sleep_ticks(1);
    }
    return 0;
}

/* ---- kernel threads ----------------------------------------------------- */

#define KTHREAD_MAX 16

typedef struct kthread_slot {
    int        used;
    pid_t      tid;
    void     (*fn)(void *);
    void      *arg;
} kthread_slot_t;

static kthread_slot_t g_kthreads[KTHREAD_MAX];
static spinlock_t     g_kthread_lock;

static void kthread_trampoline(void)
{
    process_t *p = process_current();
    void (*fn)(void *) = NULL;
    void *arg = NULL;
    uint32_t flags;

    if (p) {
        flags = spin_lock_irqsave(&g_kthread_lock);
        for (int i = 0; i < KTHREAD_MAX; i++) {
            if (g_kthreads[i].used && g_kthreads[i].tid == p->tid) {
                fn = g_kthreads[i].fn;
                arg = g_kthreads[i].arg;
                break;
            }
        }
        spin_unlock_irqrestore(&g_kthread_lock, flags);
    }

    if (fn)
        fn(arg);

    process_exit(0);
    for (;;)
        __asm__ volatile("hlt");
}

static void kthread_stub_entry(void)
{
    kthread_trampoline();
}

pid_t kthread_create(const char *name, void (*fn)(void *), void *arg)
{
    uint32_t flags;
    int slot = -1;
    pid_t pid;

    if (!fn)
        return -1;

    flags = spin_lock_irqsave(&g_kthread_lock);
    for (int i = 0; i < KTHREAD_MAX; i++) {
        if (!g_kthreads[i].used) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        g_kthreads[slot].used = 1;
        g_kthreads[slot].fn = fn;
        g_kthreads[slot].arg = arg;
        g_kthreads[slot].tid = 0;
    }
    spin_unlock_irqrestore(&g_kthread_lock, flags);

    if (slot < 0)
        return -1;

    pid = process_create(name ? name : "kthread", kthread_stub_entry);
    if (pid <= 0) {
        flags = spin_lock_irqsave(&g_kthread_lock);
        memset(&g_kthreads[slot], 0, sizeof(g_kthreads[slot]));
        spin_unlock_irqrestore(&g_kthread_lock, flags);
        return -1;
    }

    flags = spin_lock_irqsave(&g_kthread_lock);
    g_kthreads[slot].tid = pid;
    spin_unlock_irqrestore(&g_kthread_lock, flags);
    return pid;
}

int kthread_join(pid_t tid)
{
    uint64_t end = irq_timer_ticks() + us_to_ticks(5000000u); /* 5 s cap */

    if (tid <= 0)
        return -EINVAL;
    for (;;) {
        process_t *p = process_by_tid(tid);

        if (!p || p->state == PROC_ZOMBIE || p->state == PROC_UNUSED) {
            uint32_t flags = spin_lock_irqsave(&g_kthread_lock);

            for (int i = 0; i < KTHREAD_MAX; i++) {
                if (g_kthreads[i].used && g_kthreads[i].tid == tid)
                    memset(&g_kthreads[i], 0, sizeof(g_kthreads[i]));
            }
            spin_unlock_irqrestore(&g_kthread_lock, flags);
            return 0;
        }
        if (irq_timer_ticks() > end)
            return -ETIMEDOUT;
        sleep_ticks(1);
    }
}
