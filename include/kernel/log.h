#ifndef KERNEL_LOG_H
#define KERNEL_LOG_H

#include <kernel/types.h>

/*
 * Leveled kernel logging.
 *
 * Before this, every message used the same raw channel: boot noise, per-op
 * traces, driver chatter and real failures all looked identical and could not
 * be turned down. Now each line has a level and an optional category:
 *
 *   kerr("vfs: cannot mount %s\n", path);      -> [E] vfs: cannot mount /tmp
 *   kdbg("scanout %ux%u ok\n", w, h);          -> suppressed by default
 *   klogf(KLOG_WARN, "irq %u shared by %u handlers\n", irq, n);
 *
 * Levels: ERR < WARN < INFO < DBG < TRACE. Default is INFO: DBG/TRACE stay
 * compiled in but silent until klog_set_level(KLOG_DBG) is called (boot flag,
 * kshell command or a test harness).
 *
 * Rules of use:
 *   - failure paths (return -1 / errno) log at ERR or WARN, with the reason
 *   - expected early exits ("nothing to do", "not ours") log at DBG
 *   - per-frame / per-op chatter is DBG, never INFO
 */

typedef enum klog_level {
    KLOG_ERR = 0,
    KLOG_WARN = 1,
    KLOG_INFO = 2,
    KLOG_DBG = 3,
    KLOG_TRACE = 4,
    KLOG_LEVEL_MAX = KLOG_TRACE
} klog_level_t;

/* Raw line (no prefix, no level check). The kernel's print primitive. */
void klog(const char *s);

/* Leveled + formatted. `cat` may be NULL. */
int klogf_cat(const char *cat, klog_level_t lvl, const char *fmt, ...);
int klogf(klog_level_t lvl, const char *fmt, ...);

/* printf-ish helpers (no level, no output). */
int ksnprintf(char *buf, size_t cap, const char *fmt, ...);

void          klog_set_level(klog_level_t lvl);
klog_level_t  klog_level(void);
const char   *klog_level_name(klog_level_t lvl);

/* Log and stop the machine (no return). Always ERR. */
void kpanic(const char *fmt, ...) __attribute__((noreturn));

#define kerr(...)  klogf(KLOG_ERR, __VA_ARGS__)
#define kwarn(...) klogf(KLOG_WARN, __VA_ARGS__)
#define kinfo(...) klogf(KLOG_INFO, __VA_ARGS__)
#define kdbg(...)  klogf(KLOG_DBG, __VA_ARGS__)
#define ktrace(...) klogf(KLOG_TRACE, __VA_ARGS__)

/* Categorised shortcuts: KLOG_<LEVEL>(cat, fmt, ...) */
#define KLOG_ERR(cat, ...)   klogf_cat(cat, KLOG_ERR, __VA_ARGS__)
#define KLOG_WARN(cat, ...)  klogf_cat(cat, KLOG_WARN, __VA_ARGS__)
#define KLOG_INFO(cat, ...)  klogf_cat(cat, KLOG_INFO, __VA_ARGS__)
#define KLOG_DBG(cat, ...)   klogf_cat(cat, KLOG_DBG, __VA_ARGS__)
#define KLOG_TRACE(cat, ...) klogf_cat(cat, KLOG_TRACE, __VA_ARGS__)

#endif /* KERNEL_LOG_H */
