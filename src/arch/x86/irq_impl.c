#include <arch/x86/irq.h>
#include <kernel/irq.h>
#include <kernel/ktimer.h>
#include <kernel/log.h>
#include <arch/x86/idt.h>
#include <kernel/contracts/display.h>
#include <kernel/scheduler.h>
#include <drivers/driver.h>
#include <arch/x86/io.h>

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xA0
#define PIC2_DATA 0xA1

#define ICW1_INIT 0x10
#define ICW1_ICW4 0x01
#define ICW4_8086 0x01

#define PIT_CH0   0x40
#define PIT_CMD   0x43
#define PIT_CLOCK 1193182u

/* Default ~3.5ms (≈286 Hz). Overridable via irq_timer_set_period_us / SYS_SCHED_SET. */
#define IRQ_TICK_US_DEFAULT 3500u

#define IRQ_TIMER 0

static volatile uint64_t g_timer_ticks;
static volatile uint64_t g_idle_ticks;
static uint32_t g_period_us = IRQ_TICK_US_DEFAULT;

extern void irq_stub_0(void);
extern void irq_stub_1(void);
extern void irq_stub_2(void);
extern void irq_stub_3(void);
extern void irq_stub_4(void);
extern void irq_stub_5(void);
extern void irq_stub_6(void);
extern void irq_stub_7(void);
extern void irq_stub_8(void);
extern void irq_stub_9(void);
extern void irq_stub_10(void);
extern void irq_stub_11(void);
extern void irq_stub_12(void);
extern void irq_stub_13(void);
extern void irq_stub_14(void);
extern void irq_stub_15(void);

static void (*const g_irq_stubs[16])(void) = {
    irq_stub_0,  irq_stub_1,  irq_stub_2,  irq_stub_3,
    irq_stub_4,  irq_stub_5,  irq_stub_6,  irq_stub_7,
    irq_stub_8,  irq_stub_9,  irq_stub_10, irq_stub_11,
    irq_stub_12, irq_stub_13, irq_stub_14, irq_stub_15,
};

static inline void pic_outb(uint16_t port, uint8_t val)
{
    outb(port, val);
}

static void pic_remap(void)
{
    pic_outb(PIC1_CMD, ICW1_INIT | ICW1_ICW4);
    pic_outb(PIC2_CMD, ICW1_INIT | ICW1_ICW4);
    pic_outb(PIC1_DATA, 32);   /* master vector offset */
    pic_outb(PIC2_DATA, 40);   /* slave vector offset */
    pic_outb(PIC1_DATA, 4);    /* master has slave at IRQ2 */
    pic_outb(PIC2_DATA, 2);
    pic_outb(PIC1_DATA, ICW4_8086);
    pic_outb(PIC2_DATA, ICW4_8086);
    /* Mask everything; irq_init unmasks only the timer line. */
    pic_outb(PIC1_DATA, 0xFF);
    pic_outb(PIC2_DATA, 0xFF);
}

static void pit_program_hz(uint32_t hz)
{
    uint32_t div;

    if (hz < 10u)
        hz = 10u;
    if (hz > 2000u)
        hz = 2000u;
    div = PIT_CLOCK / hz;
    if (div < 1u)
        div = 1u;
    if (div > 65535u)
        div = 65535u;
    /* Channel 0, lobyte/hibyte, rate generator mode 3. */
    outb(PIT_CMD, 0x36);
    outb(PIT_CH0, (uint8_t)(div & 0xFF));
    outb(PIT_CH0, (uint8_t)((div >> 8) & 0xFF));
    /* Store actual period from programmed Hz. */
    g_period_us = 1000000u / hz;
    if (g_period_us == 0)
        g_period_us = 1;
}

static void pit_init(void)
{
    uint32_t hz = (1000000u + IRQ_TICK_US_DEFAULT / 2u) / IRQ_TICK_US_DEFAULT;
    pit_program_hz(hz);
}

static void pic_unmask_timer(void)
{
    uint8_t mask = inb(PIC1_DATA);
    mask &= (uint8_t)~(1u << IRQ_TIMER);
    outb(PIC1_DATA, mask);
}

static void timer_eoi(void)
{
    if (IRQ_TIMER >= 8)
        outb(PIC2_CMD, 0x20);
    outb(PIC1_CMD, 0x20);
}

uint64_t irq_timer_ticks(void)
{
    return g_timer_ticks;
}

uint64_t irq_idle_ticks(void)
{
    return g_idle_ticks;
}

uint32_t irq_timer_period_us(void)
{
    return g_period_us;
}

uint32_t irq_timer_set_period_us(uint32_t us)
{
    uint32_t hz;

    if (us < 500u)
        us = 500u;
    if (us > 100000u)
        us = 100000u;
    hz = (1000000u + us / 2u) / us;
    pit_program_hz(hz);
    return g_period_us;
}

/* ---- shared IRQ line registry ------------------------------------------ */

static const irq_registration_t *g_handlers[IRQ_MAX_LINE][IRQ_MAX_HANDLERS];
static irq_registration_t g_handler_pool[IRQ_MAX_LINE][IRQ_MAX_HANDLERS];
static uint32_t g_handler_n[IRQ_MAX_LINE];

void irq_mask(uint32_t irq)
{
    uint8_t mask;

    if (irq >= IRQ_MAX_LINE)
        return;
    if (irq < 8u) {
        mask = inb(PIC1_DATA);
        outb(PIC1_DATA, (uint8_t)(mask | (1u << irq)));
    } else {
        mask = inb(PIC2_DATA);
        outb(PIC2_DATA, (uint8_t)(mask | (1u << (irq - 8u))));
    }
}

void irq_unmask(uint32_t irq)
{
    uint8_t mask;

    if (irq >= IRQ_MAX_LINE)
        return;
    if (irq < 8u) {
        mask = inb(PIC1_DATA);
        outb(PIC1_DATA, (uint8_t)(mask & ~(1u << irq)));
    } else {
        mask = inb(PIC2_DATA);
        outb(PIC2_DATA, (uint8_t)(mask & ~(1u << (irq - 8u))));
        /* Cascade (2) must be open for any slave line. */
        outb(PIC1_DATA, (uint8_t)(inb(PIC1_DATA) & ~0x04u));
    }
}

int irq_request(uint32_t irq, irq_handler_t fn, void *ctx, const char *name)
{
    uint32_t slot;

    if (irq >= IRQ_MAX_LINE || !fn)
        return -1;
    if (g_handler_n[irq] >= IRQ_MAX_HANDLERS)
        return -1;
    slot = g_handler_n[irq]++;
    g_handler_pool[irq][slot].name = name;
    g_handler_pool[irq][slot].fn = fn;
    g_handler_pool[irq][slot].ctx = ctx;
    g_handlers[irq][slot] = &g_handler_pool[irq][slot];
    irq_unmask(irq);
    kdbg("[irq] irq_request line=%u name=%s\n", irq,
             name ? name : "?");
    return (int)(irq * IRQ_MAX_HANDLERS + slot + 1u);
}

int irq_free(uint32_t irq, irq_handler_t fn)
{
    uint32_t i;

    if (irq >= IRQ_MAX_LINE || !fn)
        return -1;
    for (i = 0; i < g_handler_n[irq]; i++) {
        if (g_handler_pool[irq][i].fn != fn)
            continue;
        for (uint32_t k = i; k + 1u < g_handler_n[irq]; k++) {
            g_handler_pool[irq][k] = g_handler_pool[irq][k + 1u];
            g_handlers[irq][k] = &g_handler_pool[irq][k];
        }
        g_handler_n[irq]--;
        g_handlers[irq][g_handler_n[irq]] = NULL;
        if (g_handler_n[irq] == 0)
            irq_mask(irq);
        return 0;
    }
    return -1;
}

uint32_t irq_handler_count(uint32_t irq)
{
    return irq < IRQ_MAX_LINE ? g_handler_n[irq] : 0;
}

void irq_dispatch(uint32_t irq)
{
    if (irq == IRQ_TIMER) {
        g_timer_ticks++;
        scheduler_wake_sleepers(g_timer_ticks);
        /* Deadline timers (FAZ 3): callbacks are short by contract. */
        ktimer_on_tick();
        if (scheduler_current_is_idle() || !scheduler_has_runnable_apps())
            g_idle_ticks++;
        drivers_poll();
        /* GPU drivers' IRQ bottom half: connector hotplug and vblank. The
         * real work is deferred to a work item (throttled inside). */
        display_controller_tick();
        /* EOI before preempt - schedule() may context-switch away. */
        timer_eoi();
        scheduler_on_timer();
        return;
    }

    /* Shared handlers first, then EOI: a handler may clear the source. */
    if (irq < IRQ_MAX_LINE) {
        for (uint32_t i = 0; i < g_handler_n[irq]; i++) {
            const irq_registration_t *h = g_handlers[irq][i];
            if (h && h->fn)
                h->fn(irq, h->ctx);
        }
    }

    if (irq < 8)
        outb(PIC1_CMD, 0x20);
    else {
        outb(PIC2_CMD, 0x20);
        outb(PIC1_CMD, 0x20);
    }
}

void irq_ensure_timer_unmasked(void)
{
    pic_unmask_timer();
}

void irq_init(void)
{
    g_timer_ticks = 0;
    g_idle_ticks = 0;
    g_period_us = IRQ_TICK_US_DEFAULT;
    pic_remap();
    pit_init();
    for (int i = 0; i < 16; i++)
        idt_set_irq_gate((uint8_t)(32 + i), (uint32_t)g_irq_stubs[i]);
    irq_ensure_timer_unmasked();
    __asm__ volatile("sti");
}
