#ifndef KERNEL_KSHELL_H
#define KERNEL_KSHELL_H

#include <kernel/types.h>

/*
 * Kernel text shell (console mode).
 *
 * The kernel can boot without any GUI: no display stack, no window manager, no
 * compositor - just this shell on the serial port and the PS/2 keyboard.
 * "gui=1" on the cmdline brings the desktop path back; console is the default
 * (see plan.md, "CLI-first boot").
 *
 * It is POLLED from the idle path instead of owning a kernel thread: the shell
 * must keep working even when kernel threads are exactly what is broken. Idle
 * CPUs already call drivers_poll(); this adds one non-blocking poll per pass.
 */
void kshell_init(void);
/* Non-blocking: consumes pending input, runs at most one command line. */
void kshell_poll(void);
/* Run one command line (used by the poll loop and by kunit). */
int  kshell_exec(const char *line);

#endif
