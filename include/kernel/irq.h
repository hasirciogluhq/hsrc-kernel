#ifndef KERNEL_IRQ_H
#define KERNEL_IRQ_H

#include <kernel/types.h>

/*
 * IRQ line registration (kernel side).
 *
 * Before this, irq_dispatch() only counted the timer tick and EOI'd everything
 * else: drivers had no way to be interrupt-driven, so they polled (see
 * virtio_kmd_irq_poll returning 0). Lines are shared like Linux: several
 * handlers may sit on one IRQ and each is called with its own ctx.
 *
 * Handler rules: run in interrupt context — no allocation, no sleeping, no
 * locks that can block. Queue real work and return.
 */

#define IRQ_MAX_LINE      16u
#define IRQ_MAX_HANDLERS  4u
#define IRQ_NAME_MAX      24u

typedef void (*irq_handler_t)(uint32_t irq, void *ctx);

typedef struct irq_registration {
    const char   *name;
    irq_handler_t fn;
    void         *ctx;
} irq_registration_t;

/* Register a handler and unmask the line. Returns a registration id (>0). */
int  irq_request(uint32_t irq, irq_handler_t fn, void *ctx, const char *name);
int  irq_free(uint32_t irq, irq_handler_t fn);
/* Raise the line's mask (0 = masked). */
void irq_mask(uint32_t irq);
void irq_unmask(uint32_t irq);
/* Handler count on a line (tests, kshell). */
uint32_t irq_handler_count(uint32_t irq);

#endif /* KERNEL_IRQ_H */
