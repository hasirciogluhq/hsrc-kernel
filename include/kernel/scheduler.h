#ifndef KERNEL_SCHEDULER_H
#define KERNEL_SCHEDULER_H

#include <kernel/types.h>
#include <kernel/process.h>

struct cpu;

/* Defaults: 3.5ms tick, 140ms thread life (≈40 ticks). Override via SYS_SCHED_SET. */
#define SCHED_TICK_US_DEFAULT       3500u
#define SCHED_THREAD_LIFE_US_DEFAULT 140000u

typedef struct sched_params {
    uint32_t tick_us;         /* interrupt period (µs) */
    uint32_t thread_life_us;  /* max continuous run before preempt (µs) */
    uint32_t life_ticks;      /* derived: life_us / tick_us */
    uint32_t cpu_count;       /* online HW logical CPUs (cores/SMT) */
    uint32_t threads_max;     /* per-process thread cap */
} sched_params_t;

/*
 * Live scheduler counters (FAZ 2 / T2.4). Cheap to read: no locks, values may
 * be one tick stale, which is fine for a monitor.
 */
typedef struct sched_stats {
    uint64_t ctx_switches; /* context switches since boot */
    uint64_t ticks;        /* timer ticks observed */
    uint32_t runnable;     /* READY + RUNNING OS threads right now */
    uint32_t ready_peak;   /* high-water mark of `runnable` */
    uint32_t sleeping;     /* SUSPENDED threads */
    uint32_t tick_us;      /* current tick period */
    uint32_t ready_rebuilds; /* how often the derived index was rebuilt */
    uint64_t slot_scans;   /* PROC_MAX per rebuild; the old cost was per tick */
} sched_stats_t;

void scheduler_stats(sched_stats_t *out);
/* Derived index invalidation: call after any p->state write (see
 * scheduler.c "Runnable / sleeping index"). Cheap, IRQ-safe. */
void scheduler_ready_dirty(void);
/* Best idle CPU for a waking thread (home core preferred), -1 when none. */
int  scheduler_idle_cpu_hint(process_t *p);
/* IPI a single CPU so it re-enters the scheduler. */
void scheduler_kick_cpu(int cpu);

void scheduler_init(void);
void scheduler_start(void);   /* never returns - run ready queue forever */
void schedule(void);          /* pick next ready thread (coop or timer preempt) */
void scheduler_unlock_new_thread(void); /* first entry after context_switch */
void scheduler_wake_sleepers(uint64_t now);
void scheduler_on_exit(process_t *p);
void scheduler_on_timer(void);
int  scheduler_current_is_idle(void);
int  scheduler_has_runnable_apps(void);
int  scheduler_create_idle_for_cpu(struct cpu *c);
uint64_t scheduler_tick_count(void);
uint64_t scheduler_idle_ticks(void);

/* Timing knobs (also exposed via SYS_SCHED_GET / SYS_SCHED_SET). */
uint32_t scheduler_tick_us(void);
uint32_t scheduler_thread_life_us(void);
uint32_t scheduler_life_ticks(void);
void     scheduler_get_params(sched_params_t *out);
/* 0 = leave field unchanged. Returns 0 or -errno. */
long     scheduler_set_params(uint32_t tick_us, uint32_t thread_life_us);

#endif
