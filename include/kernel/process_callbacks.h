#ifndef KERNEL_PROCESS_CALLBACKS_H
#define KERNEL_PROCESS_CALLBACKS_H

#include <kernel/types.h>

/*
 * Process callbacks (kernel-only), modelled on Windows ObRegisterCallbacks.
 *
 * A driver registers interest in one *kind* of process operation and gets a
 * PRE and/or POST callback. PRE runs before the kernel commits the operation
 * and has two powers, exactly like an object pre-operation callback:
 *
 *   1. veto      - set info->denied = 1  -> the caller gets -EACCES
 *   2. narrow    - clear bits in info->access_granted -> the operation runs
 *                  with less authority (e.g. no PROCESS_ACCESS_TERMINATE)
 *
 * POST runs after the kernel decided, for observation only (the return value
 * is ignored). This is how an antivirus-style driver watches handle opens,
 * process creation and process exit without patching the syscall table.
 *
 * Rules (enforced, not just documented):
 *   - registration is kernel-only: callbacks are kernel function pointers, so a
 *     user process can never register one;
 *   - register/unregister from inside a callback is refused (-EBUSY) so a
 *     driver cannot mutate the registry while it is being walked;
 *   - callbacks run with NO kernel lock held and with the caller's process
 *     context intact, so they may take locks, allocate and read memory;
 *   - PRE must stay short: the operation it gate-keeps is blocked meanwhile.
 *
 * The registry is a fixed table (PROCESS_CALLBACK_MAX): no allocation on the
 * notification path, so callbacks work from any context that may not allocate.
 */

struct process;

#define PROCESS_CALLBACK_MAGIC   0x5043424Bu /* 'PCBK' */
#define PROCESS_CALLBACK_VERSION 1u
#define PROCESS_CALLBACK_MAX     16

/* Access rights, one bit per way of touching a process. */
#define PROCESS_ACCESS_QUERY     (1u << 0) /* read stat/limits/thread list */
#define PROCESS_ACCESS_TERMINATE (1u << 1) /* kill the process */
#define PROCESS_ACCESS_SIGNAL    (1u << 2) /* wake / signal (reserved) */
#define PROCESS_ACCESS_SET_INFO  (1u << 3) /* priority, name (reserved) */
#define PROCESS_ACCESS_ALL       0x0000000Fu

/* What is being done to the target process. */
typedef enum {
    PROCESS_CALLBACK_OPEN = 0, /* someone opens the process for QUERY/TERMINATE */
    PROCESS_CALLBACK_CREATE,   /* a new process or thread now exists */
    PROCESS_CALLBACK_EXIT,     /* a process has just died */
    PROCESS_CALLBACK_TYPE_MAX
} EProcessCallbackTypes;

typedef enum {
    PROCESS_CALLBACK_PRE = 0, /* may veto / narrow */
    PROCESS_CALLBACK_POST     /* observe only */
} process_callback_phase_t;

/*
 * One notification. Fields marked "PRE only" are meaningless in POST.
 * `magic` + `version` let a driver detect ABI drift instead of reading garbage.
 */
typedef struct process_callback_info {
    uint32_t                  magic;
    uint32_t                  version;
    uint32_t                  size;    /* sizeof(process_callback_info_t) */
    EProcessCallbackTypes     type;
    process_callback_phase_t  phase;
    uint32_t                  access_requested;
    uint32_t                  access_granted; /* PRE: narrow this */
    int                       denied;         /* PRE: 1 -> -EACCES */
    int                       modified;       /* access_granted was narrowed */
    pid_t                     subject_tid;    /* who performs the operation */
    pid_t                     target_pid;     /* subject of the operation */
    const char               *target_name;    /* stable while the callback runs */
    int                       exit_code;      /* EXIT only */
    void                     *ctx;            /* -> registration context */
    uint32_t                  seq;            /* monotonic notification number */
} process_callback_info_t;

/* Return 0. Any non-zero return is treated as a veto in PRE (fail closed). */
typedef int (*process_callback_fn)(process_callback_info_t *info);

typedef struct process_callback_registration {
    EProcessCallbackTypes type;
    process_callback_fn   pre;   /* NULL = not interested */
    process_callback_fn   post;  /* NULL = not interested */
    void                 *ctx;   /* handed back in info->ctx */
    const char           *owner; /* driver name, shown in logs (<= 31 chars) */
} process_callback_registration_t;

typedef struct process_callback_stats {
    uint32_t registered;
    uint32_t notifications;
    uint32_t denials;
    uint32_t masks;         /* operations narrowed by a PRE callback */
    uint32_t faults;        /* callback returned non-zero or tripped a guard */
    uint32_t reentrant_blocks;
} process_callback_stats_t;

void process_callbacks_init(void);

/*
 * Register one callback pair. Returns 0 and writes *out_handle on success,
 * -EINVAL for a bad registration, -ENOSPC when the table is full,
 * -EBUSY when called from inside a callback.
 */
int  process_callbacks_register(const process_callback_registration_t *reg,
                                uint32_t *out_handle);
int  process_callbacks_unregister(uint32_t handle);
uint32_t process_callbacks_active(EProcessCallbackTypes type);
void process_callbacks_stats(process_callback_stats_t *out);
/* Human-readable dump for panic logs / the kernel shell. */
void process_callbacks_report(void);

/* ---- kernel hooks (called by process.c, not by drivers) ----------------- */

/*
 * Ask the registry whether `access` on `target` may proceed.
 * Returns 0 (allowed, possibly narrowed through *access_inout) or -EACCES.
 */
int  process_callbacks_open(uint32_t *access_inout, struct process *target);
void process_callbacks_create(struct process *p, pid_t creator_pid);
void process_callbacks_exit(struct process *p, int exit_code);

/* ---- legacy names kept for the existing tree ---------------------------- */
/* HANDLE_OPEN == PROCESS_CALLBACK_OPEN: the old enum only knew one operation. */
#define HANDLE_OPEN PROCESS_CALLBACK_OPEN

typedef struct {
    void     *begin; /* the start address of vector */
    uint32_t *size;  /* the live size of vector */
    void     *end;   /* the last element might be null ptr */
} CallBackList_t;

typedef struct {
    EProcessCallbackTypes type;
    void                 *pCallbackAddress;
} CallbackItem_t;

void *kProcessRegisterCallback(EProcessCallbackTypes t, void *pCallbackAddress);
void *kProcessUnRegisterCallback(void *pCallbackAddress);

#endif
