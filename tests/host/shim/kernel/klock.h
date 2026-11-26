/*
 * Host-side shim: the kernel spinlock header is CPU assembly, which cannot be
 * compiled for the host. The host test runner is single-threaded, so locks are
 * no-ops — the *logic* under test (freelist, coalescing, poison) is unchanged.
 *
 * Only kernel/klock.h is shimmed; everything else comes from include/.
 */
#ifndef KERNEL_KLOCK_H
#define KERNEL_KLOCK_H

#include <kernel/types.h>

typedef struct spinlock {
    volatile int locked;
} spinlock_t;

static inline void spin_init(spinlock_t *l)
{
    if (l)
        l->locked = 0;
}

static inline void spin_lock(spinlock_t *l)
{
    (void)l;
}

static inline void spin_unlock(spinlock_t *l)
{
    (void)l;
}

static inline int spin_trylock(spinlock_t *l)
{
    (void)l;
    return 1;
}

static inline uint32_t spin_lock_irqsave(spinlock_t *l)
{
    (void)l;
    return 0;
}

static inline void spin_unlock_irqrestore(spinlock_t *l, uint32_t flags)
{
    (void)l;
    (void)flags;
}

#endif
