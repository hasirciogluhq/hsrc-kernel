#ifndef KERNEL_PROCESS_H
#define KERNEL_PROCESS_H

#include <kernel/types.h>
#include <kernel/vfs.h>
#include <kernel/mm.h>
#include <kernel/env.h>
#include <kernel/argv.h>
#include <kernel/proc_abi.h>
#include <arch/x86/cpu_context.h>

struct addrspace;

/* Hard ceiling - slots are pointers only; structs/stacks grow on demand. */
#define PROC_MAX         8192
#define PROC_KSTACK_SIZE 8192
/*
 * Kernel-stack overflow detection.
 *
 * The stack comes from the heap and the kernel heap is identity-mapped, so a
 * hardware guard page is NOT available: a hole below the stack would have to
 * be punched into the shared kernel page tables (and every cloned address
 * space), which would also hide real heap accesses. Instead:
 *   - a canary word sits at the very bottom of every kstack;
 *   - the running thread's ESP is bounds-checked once per timer tick and on
 *     syscall entry.
 * A hit is fatal (kpanic) because a corrupted kstack is silent memory damage.
 */
#define PROC_KSTACK_CANARY 0xC0DEF00Du
#define PROC_KSTACK_ESP_MARGIN 32u
/*
 * User stack — Windows-like per-binary reserve (PE SizeOfStackReserve ≈ 1 MiB).
 * Contiguous kmalloc today (no guard-page grow yet). exec_header.stack_size
 * selects size at spawn; 0 → DEFAULT. Clamp: MIN..MAX.
 * Large objects (kilim::Context ~3MiB) still MUST be static/heap, not stack.
 */
#define PROC_USTACK_DEFAULT (1024u * 1024u)
#define PROC_USTACK_MIN     (64u * 1024u)
#define PROC_USTACK_MAX     (8u * 1024u * 1024u)
#define PROC_USTACK_SIZE    PROC_USTACK_DEFAULT /* legacy alias */
#define PROC_NAME_MAX    PROC_PAGE_NAME

/* fds[]: VFS fd (>=0), or tagged socket / epoll instance ids. */
#define PROC_FD_SOCK      0x40000000
#define PROC_FD_EPOLL     0x20000000
#define PROC_FD_IS_SOCK(x)  (((x) >= 0) && (((unsigned)(x) & PROC_FD_SOCK) != 0))
#define PROC_FD_IS_EPOLL(x) (((x) >= 0) && (((unsigned)(x) & PROC_FD_EPOLL) != 0))
#define PROC_FD_SOCK_ID(x)  ((int)((unsigned)(x) & 0xFF))
#define PROC_FD_EPOLL_ID(x) ((int)((unsigned)(x) & 0xFF))
#define PROC_FD_MAKE_SOCK(id)  ((int)(PROC_FD_SOCK  | ((unsigned)(id) & 0xFF)))
#define PROC_FD_MAKE_EPOLL(id) ((int)(PROC_FD_EPOLL | ((unsigned)(id) & 0xFF)))

typedef enum {
    PROC_UNUSED = 0,
    PROC_READY,      /* runnable, waiting for a CPU */
    PROC_RUNNING,    /* currently executing on a CPU */
    PROC_SUSPENDED,  /* descheduled: sleep / event / join wait */
    PROC_ZOMBIE
} proc_state_t;

typedef proc_page_entry_t proc_list_entry_t;

typedef struct proc_stat {
    pid_t    pid;
    pid_t    ppid;
    uint32_t state;
    uint32_t is_user;
    uint32_t thread_count;
    uint64_t cpu_ticks;
    uint64_t start_ticks;
    uint64_t uptime_ticks;
    uint32_t mem_bytes;
    uint32_t stack_bytes;
    uint32_t image_bytes;
    uint32_t vma_bytes;
    char     name[PROC_NAME_MAX];
} proc_stat_t;

typedef struct sys_info {
    uint64_t uptime_ticks;
    uint64_t total_cpu_ticks;
    uint64_t idle_ticks;
    uint32_t total_ram_bytes;
    uint32_t used_ram_bytes;
    uint32_t free_ram_bytes;
    uint32_t process_count;
    /* Live scheduler counters (T2.4). Appended, so earlier offsets are stable. */
    uint64_t ctx_switches;
    uint32_t runnable;
    uint32_t tick_us;
} sys_info_t;

/*
 * Schedulable unit = process_t slot.
 * Process leader (main thread): group == NULL, tid == pid.
 * Extra threads: group → leader, tid == slot pid; share leader fds/cwd/vma/env.
 */
/*
 * Absolute ceiling on threads per process (1 main + N-1 custom).
 * Soft/runtime cap is smp_cpu_count() via process_threads_max().
 */
#define PROC_THREADS_HARD_MAX 256

/*
 * Debug snapshot (Activity Monitor). Live resume = cpu_context_t + FXSAVE.
 * OS thread ≠ HW logical CPU: process_t is an OS thread; cpu_t is core/SMT.
 */
typedef struct thread_regs {
    uint32_t ebp, edi, esi, ebx;
    uint32_t edx, ecx, eax;
    uint32_t eflags;
    uint32_t eip;
    uint32_t esp;
    uint32_t cs, ds, es, fs, gs, ss;
} thread_regs_t;

typedef struct process {
    pid_t        pid;
    pid_t        ppid;
    pid_t        tid;          /* thread id (main: tid == pid) */
    proc_state_t state;
    char         name[PROC_NAME_MAX];
    int          is_user;      /* 1 = ring-3 userspace */
    int          is_idle;      /* 1 = kernel idle thread (HLT when scheduled) */
    int          cpu;          /* logical CPU currently running this OS thread (-1 if none) */
    int          home_cpu;     /* soft pack: preferred logical CPU for this app (-1 = unset) */
    int          cpu_affinity; /* hard pin: -1 = any logical CPU; else only that id */
    int          priority;     /* scheduling priority, PROC_PRIO_MIN..MAX */
    int          kill_pending; /* remote kill request observed at schedule() */
    struct process *group;     /* NULL = process leader; else owning process */
    void        *thread_arg;   /* arg for user thread entry(void *) */
    int          thread_detached;
    pid_t        join_tid;     /* if SUSPENDED joining: target tid, else 0 */
    uid_t        uid;          /* real uid - default 0 (root) */
    uid_t        euid;         /* effective uid - default 0 (root) */
    char         cwd[VFS_PATH_MAX];
    int          slot;         /* index in process table, or -1 */
    uint32_t    *kstack_base;
    uint32_t    *ustack_base;
    uint32_t     kstack_top;
    uint32_t     ustack_top;
    uint32_t     ustack_size; /* bytes allocated for ustack_base (0 = none) */
    cpu_context_t ctx;         /* playbook CPU context (esp/GP/CR3/fpu*) */
    uint8_t fpu_state[CPU_FPU_AREA_SIZE] __attribute__((aligned(16)));
    thread_regs_t regs;        /* debug mirror */
    struct process *free_next; /* freelist link when unused */
    void       (*user_entry)(void);
    int          exit_code;
    uint64_t     cpu_ticks;
    uint64_t     start_ticks;
    uint64_t     last_run_tick; /* for dynamic fair pick */
    int          wake_cpu;      /* hint: CPU idle at wake time (-1 = none) */
    uint64_t     wake_tick;    /* tick when SUSPENDED may wake (~0 = event-only) */
    uint32_t     proc_wait_gen; /* non-zero: wait until snapshot generation changes */
    int          input_wait_active; /* 1 = suspended in SYS_INPUT_WAIT */
    uint32_t     input_wait_last;   /* last seq observed by waiter */
    int          input_wait_win;    /* -1 = any window; else filter */
    int          wait_event;   /* kevent id while waiting, or -1 */
    struct process *wait_next; /* kevent waiter list link */
    uint32_t     image_bytes; /* user image size (0 for kernel threads) */
    uint32_t     load_addr;   /* user VA base of image (USER_IMAGE_BASE) */
    void        *image_pages; /* physical backing for image+bss */
    size_t       image_npages;
    struct addrspace *as;     /* per-process page directory (leader only) */
    int          fds[VFS_MAX_FD];
    vma_t        vmas[VMA_MAX];
    proc_env_t   env;
    proc_argv_t  argv;
} process_t;

void        process_init(void);
/* 0 = kstack intact and ESP in range, -1 = canary destroyed / ESP outside. */
int         process_kstack_ok(process_t *p);
/* Log (once per thread) that the kstack was corrupted from outside; kpanic
 * instead when fatal mode is on (env kstackpanic=1). */
/* 1 = this call logged the problem (first hit for that thread), 0 = already
 * reported / stack fine. */
int         process_kstack_report(process_t *p, const char *where);
void        process_kstack_set_fatal(int on);
int         process_kstack_fatal(void);
/* Hardware write watchpoint on each new stack canary (cmdline kstackwatch=1). */
void        process_kstack_set_watch(int on);
/* 1 when [addr, addr+len) touches a live kernel stack (mapping guard). */
int         process_kstack_overlaps(uint32_t addr, size_t len);
process_t  *process_current(void);
void        process_set_current(process_t *p);
process_t **process_table(void);
process_t  *process_get(pid_t pid);
process_t  *process_by_tid(pid_t tid); /* any thread slot (tid == pid for main) */
void        process_reap_graveyard(void);

pid_t process_create(const char *name, void (*entry)(void));
pid_t process_create_user(const char *name, void (*entry)(void));
/* stack_bytes: 0 = PROC_USTACK_DEFAULT; clamped to PROC_USTACK_MIN..MAX. */
pid_t process_create_user_stack(const char *name, void (*entry)(void),
                                uint32_t stack_bytes);
uint32_t process_clamp_ustack(uint32_t stack_bytes);
pid_t process_getpid(void);  /* process group / leader pid */
pid_t process_getppid(void);
pid_t process_gettid(void);  /* current thread id */
process_t *process_leader(process_t *p);
/* Scheduling priority: higher runs first; equal priorities round-robin. */
#define PROC_PRIO_MIN 0
#define PROC_PRIO_DEF 8
#define PROC_PRIO_MAX 15
int  process_clamp_priority(int prio);
int  process_set_priority(pid_t tid, int prio); /* tid 0 = current thread */
int  process_get_priority(pid_t tid);

/* Runtime per-process thread cap (= online HW threads, clamped). */
int   process_threads_max(void);
pid_t process_thread_create(void (*entry)(void *), void *arg);
void  process_thread_exit(int code);
long  process_thread_join(pid_t tid, int *status_out);
long  process_thread_detach(pid_t tid);
pid_t process_waitpid(pid_t pid, int *status_out, int options);
void  process_exit(int code);
int   process_kill(pid_t pid);
int   process_list(proc_list_entry_t *out, size_t max_entries);
int   process_list_range(proc_list_entry_t *out, size_t max_entries, size_t skip);
int   process_stat(pid_t pid, proc_stat_t *out);
int   process_sysinfo(sys_info_t *out);
void  process_account_tick(process_t *p);

/* Shared snapshot page (SYS_PROC_MAP) - publish on demand and state change. */
proc_page_t *process_page_get(void);
void         process_snapshot_mark_dirty(void);
void         process_snapshot_publish(void);

int  process_alloc_fd(process_t *p, int vfs_fd);
int  process_alloc_sock_fd(process_t *p, int sock_id);
int  process_alloc_epoll_fd(process_t *p, int epoll_id);
int  process_lookup_fd(process_t *p, int user_fd);
void process_free_fd(process_t *p, int user_fd);

void enter_usermode(uint32_t entry, uint32_t user_stack);
void thread_regs_from_stack(process_t *p);
void process_ctx_init(process_t *p);

/* Data-specific process table lock (see process.c lock-order comment). */
uint32_t process_table_lock_irqsave(void);
void     process_table_unlock_irqrestore(uint32_t flags);

#endif
