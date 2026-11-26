#include <kernel/process_callbacks.h>

#include <kernel/errno.h>
#include <kernel/klock.h>
#include <kernel/log.h>
#include <kernel/process.h>
#include <kernel/string.h>
#include <arch/x86/cpu.h>
#include <drivers/console/serial.h>

/*
 * Process callback registry — see include/kernel/process_callbacks.h for the
 * contract. Implementation notes that matter for correctness:
 *
 *   - The registry is walked under g_cb_lock, but callbacks are invoked with
 *     that lock DROPPED: a callback may call process_stat(), take g_proc_lock,
 *     allocate... Holding a lock across a driver callback would be a deadlock
 *     waiting for the first driver that does something ordinary.
 *
 *   - Because the lock is dropped, the snapshot copied out of the registry is
 *     what we walk. A registration added mid-notification therefore only sees
 *     later operations, and an unregistered callback that is already in the
 *     snapshot still runs once (bounded, and it is the same callback body the
 *     driver published, so this is safe - Windows has the same property).
 *
 *   - Reentrancy: register/unregister from inside a callback is refused, and
 *     the depth counter is per CPU so SMP does not serialise unrelated CPUs.
 */

#define PROCESS_CALLBACK_OWNER_MAX 32

typedef struct process_callback_entry {
    int                             used;
    uint32_t                        handle;
    EProcessCallbackTypes           type;
    process_callback_fn             pre;
    process_callback_fn             post;
    void                           *ctx;
    char                            owner[PROCESS_CALLBACK_OWNER_MAX];
    pid_t                           registrar_pid;
} process_callback_entry_t;

static process_callback_entry_t g_cb[PROCESS_CALLBACK_MAX];
static spinlock_t   g_cb_lock;
static uint32_t     g_cb_next_handle = 1;
static uint32_t     g_cb_seq;
static volatile int g_cb_depth[CPU_MAX];
static process_callback_stats_t g_cb_stats;
static int          g_cb_ready;

/* Type filter: a registration only ever sees notifications of its own type. */
static int cb_type_valid(EProcessCallbackTypes t)
{
    return t >= 0 && t < PROCESS_CALLBACK_TYPE_MAX;
}

static const char *cb_type_name(EProcessCallbackTypes t)
{
    switch (t) {
    case PROCESS_CALLBACK_OPEN:
        return "open";
    case PROCESS_CALLBACK_CREATE:
        return "create";
    case PROCESS_CALLBACK_EXIT:
        return "exit";
    default:
        return "?";
    }
}

void process_callbacks_init(void)
{
    spin_init(&g_cb_lock);
    memset(g_cb, 0, sizeof(g_cb));
    memset((void *)&g_cb_stats, 0, sizeof(g_cb_stats));
    for (int i = 0; i < CPU_MAX; i++)
        g_cb_depth[i] = 0;
    g_cb_next_handle = 1;
    g_cb_seq = 0;
    g_cb_ready = 1;
}

int process_callbacks_register(const process_callback_registration_t *reg,
                              uint32_t *out_handle)
{
    int slot = -1;
    uint32_t flags;
    int cpu = cpu_id();

    if (!g_cb_ready || !reg || !out_handle)
        return -EINVAL;
    if (!cb_type_valid(reg->type))
        return -EINVAL;
    if (!reg->pre && !reg->post)
        return -EINVAL; /* a registration that can never fire is a bug */
    if (cpu >= 0 && cpu < CPU_MAX && g_cb_depth[cpu] > 0) {
        g_cb_stats.reentrant_blocks++;
        return -EBUSY;
    }

    flags = spin_lock_irqsave(&g_cb_lock);
    for (int i = 0; i < PROCESS_CALLBACK_MAX; i++) {
        if (!g_cb[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&g_cb_lock, flags);
        return -ENOSPC;
    }

    g_cb[slot].used = 1;
    g_cb[slot].handle = g_cb_next_handle++;
    if (g_cb_next_handle == 0)
        g_cb_next_handle = 1; /* handles are never 0 */
    g_cb[slot].type = reg->type;
    g_cb[slot].pre = reg->pre;
    g_cb[slot].post = reg->post;
    g_cb[slot].ctx = reg->ctx;
    g_cb[slot].registrar_pid = process_current() ? process_current()->pid : 0;
    memset(g_cb[slot].owner, 0, sizeof(g_cb[slot].owner));
    if (reg->owner)
        strncpy(g_cb[slot].owner, reg->owner, sizeof(g_cb[slot].owner) - 1u);
    g_cb_stats.registered++;
    *out_handle = g_cb[slot].handle;
    spin_unlock_irqrestore(&g_cb_lock, flags);

    kdbg("[proccb] register %s owner=%s handle=%u\n", cb_type_name(reg->type),
         g_cb[slot].owner, g_cb[slot].handle);
    return 0;
}

int process_callbacks_unregister(uint32_t handle)
{
    uint32_t flags;
    int cpu = cpu_id();
    int rc = -ENOENT;

    if (!g_cb_ready || handle == 0)
        return -EINVAL;
    if (cpu >= 0 && cpu < CPU_MAX && g_cb_depth[cpu] > 0) {
        g_cb_stats.reentrant_blocks++;
        return -EBUSY;
    }

    flags = spin_lock_irqsave(&g_cb_lock);
    for (int i = 0; i < PROCESS_CALLBACK_MAX; i++) {
        if (g_cb[i].used && g_cb[i].handle == handle) {
            kdbg("[proccb] unregister %s owner=%s handle=%u\n",
                 cb_type_name(g_cb[i].type), g_cb[i].owner, handle);
            memset(&g_cb[i], 0, sizeof(g_cb[i]));
            rc = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&g_cb_lock, flags);
    return rc;
}

uint32_t process_callbacks_active(EProcessCallbackTypes type)
{
    uint32_t flags;
    uint32_t n = 0;

    if (!cb_type_valid(type))
        return 0;
    flags = spin_lock_irqsave(&g_cb_lock);
    for (int i = 0; i < PROCESS_CALLBACK_MAX; i++) {
        if (g_cb[i].used && g_cb[i].type == type)
            n++;
    }
    spin_unlock_irqrestore(&g_cb_lock, flags);
    return n;
}

void process_callbacks_stats(process_callback_stats_t *out)
{
    if (!out)
        return;
    *out = g_cb_stats;
}

void process_callbacks_report(void)
{
    process_callback_stats_t st;

    process_callbacks_stats(&st);
    klog("[proccb] registered=");
    serial_print_uint(st.registered);
    klog(" notifications=");
    serial_print_uint(st.notifications);
    klog(" denials=");
    serial_print_uint(st.denials);
    klog(" masks=");
    serial_print_uint(st.masks);
    klog(" faults=");
    serial_print_uint(st.faults);
    klog(" reentrant=");
    serial_print_uint(st.reentrant_blocks);
    klog("\n");
}

/* ------------------------------------------------------------------------- */

typedef struct {
    process_callback_fn fn;
    void               *ctx;
} cb_call_t;

/*
 * Copy the callbacks interested in (type, phase) out of the registry.
 * Returns how many were copied; the caller invokes them with no lock held.
 */
static int cb_snapshot(EProcessCallbackTypes type, process_callback_phase_t phase,
                       cb_call_t *out, int max)
{
    uint32_t flags = spin_lock_irqsave(&g_cb_lock);
    int n = 0;

    for (int i = 0; i < PROCESS_CALLBACK_MAX && n < max; i++) {
        process_callback_fn fn;

        if (!g_cb[i].used || g_cb[i].type != type)
            continue;
        fn = (phase == PROCESS_CALLBACK_PRE) ? g_cb[i].pre : g_cb[i].post;
        if (!fn)
            continue;
        out[n].fn = fn;
        out[n].ctx = g_cb[i].ctx;
        n++;
    }
    spin_unlock_irqrestore(&g_cb_lock, flags);
    return n;
}

static void cb_info_init(process_callback_info_t *info, EProcessCallbackTypes type,
                         process_callback_phase_t phase, struct process *target,
                         uint32_t access)
{
    memset(info, 0, sizeof(*info));
    info->magic = PROCESS_CALLBACK_MAGIC;
    info->version = PROCESS_CALLBACK_VERSION;
    info->size = (uint32_t)sizeof(*info);
    info->type = type;
    info->phase = phase;
    info->access_requested = access;
    info->access_granted = access;
    /* seq is assigned per notification, not per callback, just below. */
    if (target) {
        info->target_pid = target->pid;
        info->target_name = target->name;
    }
}

/*
 * PRE pass: every callback may veto and may narrow access_granted.
 * The first veto stops the pass (-EACCES is final, later callbacks are not
 * consulted - same as a failing Windows pre-operation callback).
 */
static int cb_run_pre(EProcessCallbackTypes type, struct process *target,
                      uint32_t *access_inout, int exit_code)
{
    cb_call_t calls[PROCESS_CALLBACK_MAX];
    process_callback_info_t info;
    process_t *cur = process_current();
    int n, cpu = cpu_id();
    uint32_t access = access_inout ? *access_inout : 0;

    n = cb_snapshot(type, PROCESS_CALLBACK_PRE, calls, PROCESS_CALLBACK_MAX);
    if (n <= 0)
        return 0;

    cb_info_init(&info, type, PROCESS_CALLBACK_PRE, target, access);
    info.subject_tid = cur ? cur->tid : 0;
    info.exit_code = exit_code;
    info.seq = ++g_cb_seq;
    g_cb_stats.notifications += (uint32_t)n;

    if (cpu >= 0 && cpu < CPU_MAX)
        g_cb_depth[cpu]++;
    for (int i = 0; i < n; i++) {
        int rc;

        info.ctx = calls[i].ctx;
        rc = calls[i].fn(&info);
        if (info.magic != PROCESS_CALLBACK_MAGIC) {
            g_cb_stats.faults++;
            info.denied = 1; /* a callback that corrupts its info is not trusted */
        }
        if (rc != 0) {
            g_cb_stats.faults++;
            info.denied = 1; /* fail closed */
        }
        if (info.denied)
            break;
    }
    if (cpu >= 0 && cpu < CPU_MAX && g_cb_depth[cpu] > 0)
        g_cb_depth[cpu]--;

    if (access_inout && info.access_granted != access) {
        *access_inout = info.access_granted;
        info.modified = 1;
        g_cb_stats.masks++;
    }
    if (info.denied) {
        g_cb_stats.denials++;
        if (target)
            kdbg("[proccb] DENY %s tid=%u target=%s(%u) access=0x%x\n",
                 cb_type_name(type), (uint32_t)info.subject_tid,
                 target->name, (uint32_t)target->pid, access);
        return -EACCES;
    }
    return 0;
}

/* POST pass: observers. Return values are collected for stats only. */
static void cb_run_post(EProcessCallbackTypes type, struct process *target,
                        uint32_t access, int exit_code)
{
    cb_call_t calls[PROCESS_CALLBACK_MAX];
    process_callback_info_t info;
    process_t *cur = process_current();
    int n, cpu = cpu_id();

    n = cb_snapshot(type, PROCESS_CALLBACK_POST, calls, PROCESS_CALLBACK_MAX);
    if (n <= 0)
        return;

    cb_info_init(&info, type, PROCESS_CALLBACK_POST, target, access);
    info.subject_tid = cur ? cur->tid : 0;
    info.exit_code = exit_code;
    info.seq = ++g_cb_seq;
    g_cb_stats.notifications += (uint32_t)n;

    if (cpu >= 0 && cpu < CPU_MAX)
        g_cb_depth[cpu]++;
    for (int i = 0; i < n; i++) {
        info.ctx = calls[i].ctx;
        if (calls[i].fn(&info) != 0)
            g_cb_stats.faults++;
        if (info.magic != PROCESS_CALLBACK_MAGIC) {
            g_cb_stats.faults++;
            /* Reset so the next observer gets a usable structure. */
            cb_info_init(&info, type, PROCESS_CALLBACK_POST, target, access);
            info.seq = ++g_cb_seq;
        }
    }
    if (cpu >= 0 && cpu < CPU_MAX && g_cb_depth[cpu] > 0)
        g_cb_depth[cpu]--;
}

/* ---- kernel hooks ------------------------------------------------------- */

int process_callbacks_open(uint32_t *access_inout, struct process *target)
{
    uint32_t granted;
    int rc;

    if (!g_cb_ready || !target || !access_inout)
        return 0;
    granted = *access_inout;
    rc = cb_run_pre(PROCESS_CALLBACK_OPEN, target, &granted, 0);
    if (rc < 0)
        return rc;
    /* A narrowed mask may have removed the right the caller needs. */
    if (granted == 0)
        return -EACCES;
    cb_run_post(PROCESS_CALLBACK_OPEN, target, granted, 0);
    *access_inout = granted;
    return 0;
}

void process_callbacks_create(struct process *p, pid_t creator_pid)
{
    process_callback_info_t info;
    cb_call_t calls[PROCESS_CALLBACK_MAX];
    process_t *cur = process_current();
    int n, cpu = cpu_id();

    if (!g_cb_ready || !p)
        return;
    (void)creator_pid; /* creator is the current thread on this path */
    n = cb_snapshot(PROCESS_CALLBACK_CREATE, PROCESS_CALLBACK_POST, calls,
                    PROCESS_CALLBACK_MAX);
    if (n <= 0)
        return;

    cb_info_init(&info, PROCESS_CALLBACK_CREATE, PROCESS_CALLBACK_POST, p, 0);
    info.subject_tid = cur ? cur->tid : 0;
    info.seq = ++g_cb_seq;
    g_cb_stats.notifications += (uint32_t)n;

    if (cpu >= 0 && cpu < CPU_MAX)
        g_cb_depth[cpu]++;
    for (int i = 0; i < n; i++) {
        info.ctx = calls[i].ctx;
        if (calls[i].fn(&info) != 0)
            g_cb_stats.faults++;
    }
    if (cpu >= 0 && cpu < CPU_MAX && g_cb_depth[cpu] > 0)
        g_cb_depth[cpu]--;
}

void process_callbacks_exit(struct process *p, int exit_code)
{
    /* EXIT has no veto: the process is already dying. Pre and post are both
     * observers here, which is why only POST callbacks are consulted. */
    if (!g_cb_ready || !p)
        return;
    cb_run_post(PROCESS_CALLBACK_EXIT, p, 0, exit_code);
}

/* ---- legacy API --------------------------------------------------------- */

/*
 * The tree's older declarations passed a raw address. They now forward into the
 * registry with the type the enum can express; drivers should use
 * process_callbacks_register() and get PRE/POST plus access narrowing.
 */
void *kProcessRegisterCallback(EProcessCallbackTypes t, void *pCallbackAddress)
{
    process_callback_registration_t reg;
    uint32_t handle = 0;

    if (!pCallbackAddress || !cb_type_valid(t))
        return NULL;
    memset(&reg, 0, sizeof(reg));
    reg.type = t;
    reg.pre = (process_callback_fn)pCallbackAddress;
    reg.owner = "legacy";
    if (process_callbacks_register(&reg, &handle) < 0)
        return NULL;
    return (void *)(uintptr_t)handle;
}

void *kProcessUnRegisterCallback(void *pCallbackAddress)
{
    uint32_t handle = (uint32_t)(uintptr_t)pCallbackAddress;

    if (handle == 0)
        return NULL;
    return process_callbacks_unregister(handle) == 0 ? pCallbackAddress : NULL;
}
