#ifndef KERNEL_KTIMER_H
#define KERNEL_KTIMER_H

#include <kernel/types.h>

/*
 * Deferred work (FAZ 3).
 *
 * Three pieces, in increasing order of "how much may I block":
 *
 *   ktimer      one-shot / periodic deadline. Callback runs in TIMER IRQ
 *               context: short, non-blocking, no allocation. Schedule the real
 *               work with workqueue_submit() from inside the callback.
 *   workqueue   FIFO of function pointers run by one kernel worker thread.
 *               Can block, can allocate, can take locks (no spinlocks held by
 *               the caller at submit time).
 *   kthread     plain kernel thread: own kernel stack, own 8 KiB slot, run by
 *               the normal scheduler. Use it for long-lived loops.
 *
 * Why this exists: before it, every deferred action had to be wired into the
 * timer IRQ or polled from drivers_poll(). Networking (TCP RTO), driver
 * debounce and UI timeouts all needed it.
 */

typedef void (*ktimer_fn_t)(void *arg);
typedef void (*work_fn_t)(void *arg);

#define KTIMER_MAX 32

void ktimer_init(void);
/* Returns a timer id (>0), or -errno. */
int  ktimer_start(uint32_t delay_us, ktimer_fn_t fn, void *arg);
int  ktimer_start_periodic(uint32_t period_us, ktimer_fn_t fn, void *arg);
int  ktimer_cancel(int id);
uint32_t ktimer_pending(void);
uint32_t ktimer_fired_count(void);
/* Called from the timer interrupt path (scheduler_on_timer). */
void ktimer_on_tick(void);

/* ---- workqueue ---------------------------------------------------------- */

#define WORKQUEUE_MAX 64

void workqueue_init(void);
/* Returns 0 on success, -EAGAIN when the queue is full. Safe from IRQ. */
int  workqueue_submit(work_fn_t fn, void *arg);
uint32_t workqueue_pending(void);
/* Wait until the queue is empty (blocks the caller, kernel thread only). */
int  workqueue_flush(uint32_t timeout_ms);

/* ---- kernel threads ----------------------------------------------------- */

/* Create a kernel thread (own kstack, no user address space). */
pid_t kthread_create(const char *name, void (*fn)(void *), void *arg);
/* Suspend until the thread exits; 0 on success. */
int   kthread_join(pid_t tid);

#endif
