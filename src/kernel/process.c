#include <kernel/process.h>
#include <kernel/process_callbacks.h>
#include <kernel/env.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/log.h>
#include <kernel/bootmem.h>
#include <kernel/mm.h>
#include <kernel/vmm.h>
#include <kernel/string.h>
#include <kernel/scheduler.h>
#include <kernel/sync.h>
#include <kernel/socket.h>
#include <kernel/epoll.h>
#include <kernel/syscall.h>
#include <kernel/vfs.h>
#include <kernel/contracts/display.h>
#include <kernel/smp.h>
#include <kernel/klock.h>
#include <drivers/console/serial.h>
#include <arch/x86/gdt.h>
#include <arch/x86/cpu.h>
#include <arch/x86/irq.h>
#include <arch/x86/lapic.h>

/*
 * Process table ownership (SMP playbook):
 *   g_procs[] / freelist / graveyard / next_pid — compound updates under g_proc_lock.
 * Lock order (never reverse — AB-BA forbidden):
 *   g_sched_lock → g_proc_lock → g_vmm_lock → g_heap_lock
 *   g_sync_lock  → g_proc_lock
 * Never take g_sched_lock or g_sync_lock while holding g_proc_lock.
 */
static process_t *g_procs[PROC_MAX];
static process_t *g_proc_freelist;
static process_t *g_exit_graveyard;
static pid_t      next_pid = 1;
static spinlock_t g_proc_lock;

static proc_page_t g_proc_page;
static int         g_proc_page_dirty = 1;
static uint64_t    g_proc_page_last_tick;

/* kstack canary bookkeeping (defined next to process_kstack_ok). */
static void kstack_clear_seen(int slot);
static int  g_kstack_watch;

uint32_t process_table_lock_irqsave(void)
{
    return spin_lock_irqsave(&g_proc_lock);
}

void process_table_unlock_irqrestore(uint32_t flags)
{
    spin_unlock_irqrestore(&g_proc_lock, flags);
}

static void process_push_freelist(process_t *p)
{
    if (!p)
        return;
    p->state = PROC_UNUSED;
    p->slot = -1;
    p->free_next = g_proc_freelist;
    g_proc_freelist = p;
}

static process_t *process_pop_freelist(void)
{
    process_t *p = g_proc_freelist;
    if (!p)
        return NULL;
    g_proc_freelist = p->free_next;
    p->free_next = NULL;
    return p;
}

static process_t *process_alloc_struct(void)
{
    process_t *p;
    uint32_t *kbase;
    uint32_t flags;

    flags = process_table_lock_irqsave();
    p = process_pop_freelist();
    process_table_unlock_irqrestore(flags);
    if (p)
        return p;

    /* Heap alloc outside proc lock (order: never heap→proc). */
    p = (process_t *)kmalloc(sizeof(*p));
    if (!p)
        return NULL;
    memset(p, 0, sizeof(*p));

    /*
     * Page-aligned, page-sized stack (2 pages at the moment).
     *
     * The heap neighbours of a stack must never share a page with it: other
     * kernel code maps heap buffers into user address spaces at their identity
     * VA with whole-page granularity (vmm_map_buf_user), so a stack that shares
     * a page with such a buffer is writable from ring 3. See B2 in task.md.
     */
    kbase = (uint32_t *)kmalloc_aligned(PROC_KSTACK_SIZE, PAGE_SIZE);
    if (!kbase) {
        kfree(p);
        return NULL;
    }
    p->kstack_base = kbase;
    p->ustack_base = NULL;
    p->ustack_size = 0;
    return p;
}

/*
 * Grow/replace user stack physical backing to at least `want` bytes (clamped).
 * Freelist may already hold a larger stack — keep it (no shrink).
 * Canonical VA mapping is applied later via process_map_ustack().
 */
static int process_ensure_ustack(process_t *p, uint32_t want)
{
    uint32_t need;
    void *nb;
    size_t npages;

    if (!p)
        return -1;
    need = process_clamp_ustack(want);
    if (p->ustack_base && p->ustack_size >= need) {
        p->ustack_top = USER_STACK_TOP;
        return 0;
    }
    npages = need / PAGE_SIZE;
    nb = mm_alloc_pages(npages);
    if (!nb)
        return -1;
    memset(nb, 0, need);
    if (process_kstack_overlaps((uint32_t)(uintptr_t)nb, need))
        kerr("[mm] OVERLAP: ustack 0x%x+%u sits on a kernel stack\n",
             (uint32_t)(uintptr_t)nb, need);
    if (p->ustack_base) {
        /*
         * B2 root cause: the old stack pages were returned to the heap while
         * their PTEs stayed in the address space. The next fault on that VA
         * range saw "already mapped" and the process kept writing into memory
         * that had already been handed to someone else - including other
         * threads' kernel stacks. Unmap first, then free.
         */
        if (p->as && p->ustack_size)
            vmm_unmap_pages(p->as, USER_STACK_TOP - p->ustack_size,
                            p->ustack_size / PAGE_SIZE);
        mm_free_pages(p->ustack_base, p->ustack_size / PAGE_SIZE);
    }
    p->ustack_base = (uint32_t *)nb;
    p->ustack_size = need;
    p->ustack_top = USER_STACK_TOP;
    return 0;
}

/*
 * Map the top window of the stack reserve. The rest faults in through
 * mm_fault(): a deep call stack grows on its own instead of dying with
 * "killing user process" as it did before the page-fault path existed.
 */
static int process_map_ustack(process_t *p)
{
    uint32_t va;
    uint32_t eager;
    size_t npages;

    if (!p || !p->as || !p->ustack_base || p->ustack_size == 0)
        return -1;
    eager = p->ustack_size < MM_STACK_EAGER_BYTES ? p->ustack_size
                                                  : MM_STACK_EAGER_BYTES;
    npages = eager / PAGE_SIZE;
    if (npages == 0)
        npages = 1;
    va = USER_STACK_TOP - (uint32_t)npages * PAGE_SIZE;
    if (vmm_map_pages(p->as, va, (uint32_t)(uintptr_t)p->ustack_base +
                                      (p->ustack_size - (uint32_t)npages * PAGE_SIZE),
                      npages, VMM_WRITE | VMM_USER) < 0)
        return -1;
    p->ustack_top = USER_STACK_TOP;
    return 0;
}

static void process_teardown_user_mem(process_t *p)
{
    int i;

    if (!p || !p->is_user)
        return;

    /* Only the leader owns the address space / image. */
    if (p->group)
        return;

    for (i = 0; i < VMA_MAX; i++) {
        if (!p->vmas[i].used)
            continue;
        if (p->as)
            vmm_unmap_pages(p->as, p->vmas[i].start, p->vmas[i].npages);
        mm_free_pages(p->vmas[i].pages, p->vmas[i].npages);
        memset(&p->vmas[i], 0, sizeof(p->vmas[i]));
    }

    if (p->as && p->image_pages && p->image_npages) {
        vmm_unmap_pages(p->as, p->load_addr ? p->load_addr : USER_IMAGE_BASE,
                        p->image_npages);
        mm_free_pages(p->image_pages, p->image_npages);
        p->image_pages = NULL;
        p->image_npages = 0;
        p->image_bytes = 0;
        p->load_addr = 0;
    }

    if (p->as && p->ustack_base && p->ustack_size) {
        vmm_unmap_pages(p->as, USER_STACK_TOP - p->ustack_size,
                        p->ustack_size / PAGE_SIZE);
    }

    if (p->as) {
        addrspace_destroy(p->as);
        p->as = NULL;
    }
}

uint32_t process_clamp_ustack(uint32_t stack_bytes)
{
    uint32_t n = stack_bytes;

    if (n == 0)
        n = PROC_USTACK_DEFAULT;
    if (n < PROC_USTACK_MIN)
        n = PROC_USTACK_MIN;
    if (n > PROC_USTACK_MAX)
        n = PROC_USTACK_MAX;
    /* 4 KiB align up */
    n = (n + 4095u) & ~4095u;
    if (n > PROC_USTACK_MAX)
        n = PROC_USTACK_MAX;
    return n;
}

static void process_clear_slot(process_t *p)
{
    uint32_t *kbase;
    uint32_t *ubase;
    uint32_t usize;
    int slot;
    uint32_t flags;

    if (!p)
        return;

    kbase = p->kstack_base;
    ubase = p->ustack_base;
    usize = p->ustack_size;
    slot = p->slot;

    flags = process_table_lock_irqsave();
    if (slot >= 0 && slot < PROC_MAX && g_procs[slot] == p)
        g_procs[slot] = NULL;

    memset(p, 0, sizeof(*p));
    p->kstack_base = kbase;
    p->ustack_base = ubase;
    p->ustack_size = usize;
    for (int fd = 0; fd < VFS_MAX_FD; fd++)
        p->fds[fd] = -1;

    process_push_freelist(p);
    process_table_unlock_irqrestore(flags);
    process_snapshot_mark_dirty();
}

static uint32_t process_stack_bytes(const process_t *p)
{
    if (!p || p->state == PROC_UNUSED)
        return 0;
    uint32_t total = PROC_KSTACK_SIZE;
    if (p->is_user)
        total += p->ustack_size ? p->ustack_size : PROC_USTACK_DEFAULT;
    return total;
}

static uint32_t process_vma_bytes(const process_t *p)
{
    uint32_t total = 0;

    if (!p || p->state == PROC_UNUSED)
        return 0;

    for (int i = 0; i < VMA_MAX; i++) {
        if (!p->vmas[i].used)
            continue;
        total += (uint32_t)(p->vmas[i].npages * PAGE_SIZE);
    }
    return total;
}

static uint32_t process_mem_bytes(const process_t *p)
{
    uint32_t total = 0;

    if (!p || p->state == PROC_UNUSED)
        return 0;

    total += (uint32_t)sizeof(process_t);
    total += process_stack_bytes(p);
    total += p->image_bytes;
    total += process_vma_bytes(p);

    return total;
}

/* Live OS threads: leader + extras that are not UNUSED/ZOMBIE. */
static uint32_t process_group_thread_count(const process_t *lead)
{
    uint32_t n = 0;

    if (!lead || lead->state == PROC_UNUSED || lead->state == PROC_ZOMBIE)
        return 0;
    n = 1;
    for (int j = 0; j < PROC_MAX; j++) {
        process_t *th = g_procs[j];
        if (!th || th->group != lead)
            continue;
        if (th->state == PROC_UNUSED || th->state == PROC_ZOMBIE)
            continue;
        n++;
    }
    return n;
}

/*
 * Process-level state for monitors: any Running > any Ready > Suspended.
 * Avoids "Suspended" while a worker thread is still on CPU.
 */
static proc_state_t process_group_state(const process_t *lead)
{
    int any_ready = 0;
    int any_susp = 0;

    if (!lead || lead->state == PROC_UNUSED)
        return PROC_UNUSED;
    if (lead->state == PROC_ZOMBIE)
        return PROC_ZOMBIE;

    if (lead->state == PROC_RUNNING)
        return PROC_RUNNING;
    if (lead->state == PROC_READY)
        any_ready = 1;
    else if (lead->state == PROC_SUSPENDED)
        any_susp = 1;

    for (int j = 0; j < PROC_MAX; j++) {
        process_t *th = g_procs[j];
        if (!th || th->group != lead)
            continue;
        if (th->state == PROC_UNUSED || th->state == PROC_ZOMBIE)
            continue;
        if (th->state == PROC_RUNNING)
            return PROC_RUNNING;
        if (th->state == PROC_READY)
            any_ready = 1;
        else if (th->state == PROC_SUSPENDED)
            any_susp = 1;
    }

    if (any_ready)
        return PROC_READY;
    if (any_susp)
        return PROC_SUSPENDED;
    return lead->state;
}

static uint64_t process_sum_cpu_ticks(void)
{
    uint64_t sum = 0;

    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        if (!p || p->state == PROC_UNUSED)
            continue;
        sum += p->cpu_ticks;
    }
    return sum;
}

static uint64_t process_uptime_ticks(const process_t *p, uint64_t now_ticks)
{
    if (!p || now_ticks < p->start_ticks)
        return 0;
    return now_ticks - p->start_ticks;
}

static void process_free_console(pid_t pid)
{
    (void)pid;
}

static void process_free_windows(pid_t pid)
{
    const display_controller_api_t *disp = display_controller_api_get();
    if (disp && disp->cleanup_pid)
        disp->cleanup_pid((uint32_t)pid);
}

static void process_release_fds(process_t *p)
{
    if (!p)
        return;

    for (int i = 0; i < VFS_MAX_FD; i++) {
        int fd = p->fds[i];
        if (fd < 0)
            continue;
        if (PROC_FD_IS_SOCK(fd))
            (void)sock_close(PROC_FD_SOCK_ID(fd));
        else if (PROC_FD_IS_EPOLL(fd))
            (void)epoll_close_inst(PROC_FD_EPOLL_ID(fd));
        else
            (void)vfs_close(fd);
        p->fds[i] = -1;
    }
}

static void process_trampoline(void (*entry)(void))
{
    scheduler_unlock_new_thread();
    entry();
    process_exit(0);
}

static void user_trampoline(void (*entry)(void))
{
    process_t *p;

    scheduler_unlock_new_thread();
    p = process_current();
    /* Authoritative entry - stack arg can be stale after context_switch. */
    if (p && p->user_entry)
        entry = p->user_entry;
    klog("[user] enter name=");
    klog(p && p->name[0] ? p->name : "?");
    klog(" entry=");
    serial_print_hex((uint32_t)(uintptr_t)entry);
    klog(" ustack=");
    serial_print_hex(p ? p->ustack_top : 0);
    klog("\n");
    if (!p || !entry) {
        klog("[user] FATAL: bad trampoline state\n");
        for (;;)
            __asm__ volatile("hlt");
    }
    gdt_set_kernel_stack(p->kstack_top);
    enter_usermode((uint32_t)entry, p->ustack_top);
    klog("[user] FATAL: enter_usermode returned\n");
    for (;;)
        __asm__ volatile("hlt");
}

/* Extra threads: cdecl entry(void *arg) with arg on the user stack. */
static void user_thread_trampoline(void (*entry)(void))
{
    process_t *t;
    uint32_t *usp;

    scheduler_unlock_new_thread();
    t = process_current();
    if (t && t->user_entry)
        entry = t->user_entry;
    if (!t || !entry) {
        klog("[user] FATAL: bad thread trampoline\n");
        for (;;)
            __asm__ volatile("hlt");
    }
    gdt_set_kernel_stack(t->kstack_top);
    usp = (uint32_t *)t->ustack_top;
    *--usp = (uint32_t)(uintptr_t)t->thread_arg;
    *--usp = 0; /* ret - SDK bootstrap calls SYS_THREAD_EXIT */
    enter_usermode((uint32_t)(uintptr_t)entry, (uint32_t)(uintptr_t)usp);
    for (;;)
        __asm__ volatile("hlt");
}

process_t *process_leader(process_t *p)
{
    if (!p)
        return NULL;
    return p->group ? p->group : p;
}

static int process_count_threads(process_t *lead)
{
    int n = 0;

    if (!lead)
        return 0;
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        if (!p || p->state == PROC_UNUSED)
            continue;
        if (p == lead || p->group == lead)
            n++;
    }
    return n;
}

static void process_wake_joiners(pid_t tid)
{
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        if (!p || p->state != PROC_SUSPENDED || p->join_tid == 0)
            continue;
        if (p->join_tid == tid)
            process_wake(p);
    }
}

static void process_kill_thread_slot(process_t *t, int code)
{
    if (!t || t->state == PROC_UNUSED || t->state == PROC_ZOMBIE)
        return;
    if (t->state == PROC_RUNNING && t->cpu >= 0 && t->cpu != cpu_id()) {
        cpu_t *remote = cpu_get(t->cpu);
        t->kill_pending = 1;
        t->exit_code = code;
        if (remote)
            lapic_send_ipi(remote->apic_id, LAPIC_IPI_VECTOR);
        return;
    }
    t->exit_code = code;
    t->kill_pending = 0;
    t->state = PROC_ZOMBIE;
    t->cpu = -1;
    process_wake_joiners(t->tid);
    if (t->thread_detached)
        process_clear_slot(t);
}

static int process_find_slot(void)
{
    /* Caller must hold g_proc_lock. */
    for (int i = 0; i < PROC_MAX; i++) {
        if (!g_procs[i])
            return i;
    }
    return -1;
}

/*
 * need_ustack: allocate/ensure user stack before READY publish.
 * ustack_req: 0 → PROC_USTACK_DEFAULT (Windows-like 1 MiB).
 */
static process_t *alloc_process(const char *name, int need_ustack, uint32_t ustack_req)
{
    process_t *p;
    uint32_t *kbase;
    uint32_t *ubase;
    uint32_t usize;
    int idx;
    pid_t pid;
    uint32_t flags;
    process_t *zombies[PROC_MAX];
    int nz = 0;
    int cfd;

    p = process_alloc_struct();
    if (!p)
        return NULL;

    if (need_ustack && process_ensure_ustack(p, ustack_req) < 0) {
        flags = process_table_lock_irqsave();
        process_push_freelist(p);
        process_table_unlock_irqrestore(flags);
        return NULL;
    }

    kbase = p->kstack_base;
    ubase = p->ustack_base;
    usize = p->ustack_size;
    memset(p, 0, sizeof(*p));
    p->kstack_base = kbase;
    p->ustack_base = ubase;
    p->ustack_size = usize;

    {
        process_t *cur = process_current();
        process_t *lead = process_leader(cur);
        p->ppid = lead ? lead->pid : 0;
        p->state = PROC_READY;
        scheduler_ready_dirty();
        p->cpu = -1;
        p->home_cpu = -1;
        p->cpu_affinity = -1;
        p->wake_cpu = -1;
        p->priority = PROC_PRIO_DEF;
        p->kill_pending = 0;
        p->group = NULL;
        p->thread_arg = NULL;
        p->thread_detached = 0;
        p->join_tid = 0;
        p->wait_event = -1;
        p->wait_next = NULL;
        p->last_run_tick = 0;
        strncpy(p->name, name, PROC_NAME_MAX - 1);
        p->kstack_top = (uint32_t)((uint8_t *)kbase + PROC_KSTACK_SIZE);
        p->ustack_top = ubase ? USER_STACK_TOP : 0;
        p->start_ticks = scheduler_tick_count();
        for (int f = 0; f < VFS_MAX_FD; f++)
            p->fds[f] = -1;

        if (lead) {
            p->uid = lead->uid;
            p->euid = lead->euid;
            strncpy(p->cwd, lead->cwd, sizeof(p->cwd) - 1);
        } else {
            p->uid = 0;
            p->euid = 0;
            strcpy(p->cwd, "/");
        }

        env_inherit(p, lead);
    }

    cfd = vfs_open("/dev/console", O_RDWR);
    if (cfd >= 0) {
        p->fds[STDIN_FILENO] = cfd;
        p->fds[STDOUT_FILENO] = cfd;
        p->fds[STDERR_FILENO] = cfd;
    }

    /* Publish only when fully initialized (playbook: no half-ready struct). */
    flags = process_table_lock_irqsave();
    idx = process_find_slot();
    if (idx < 0) {
        for (int i = 0; i < PROC_MAX; i++) {
            process_t *z = g_procs[i];
            if (!z || z->state != PROC_ZOMBIE)
                continue;
            g_procs[i] = NULL;
            if (nz < PROC_MAX)
                zombies[nz++] = z;
        }
        idx = process_find_slot();
    }
    if (idx < 0) {
        process_push_freelist(p);
        process_table_unlock_irqrestore(flags);
        for (int i = 0; i < nz; i++) {
            process_release_fds(zombies[i]);
            flags = process_table_lock_irqsave();
            process_push_freelist(zombies[i]);
            process_table_unlock_irqrestore(flags);
        }
        return NULL;
    }

    pid = next_pid++;
    p->slot = idx;
    p->pid = pid;
    p->tid = pid;
    __asm__ volatile("" ::: "memory");
    g_procs[idx] = p;
    process_table_unlock_irqrestore(flags);

    for (int i = 0; i < nz; i++) {
        process_release_fds(zombies[i]);
        flags = process_table_lock_irqsave();
        process_push_freelist(zombies[i]);
        process_table_unlock_irqrestore(flags);
    }

    process_snapshot_mark_dirty();
    return p;
}

static void fpu_area_init(void *area)
{
    memset(area, 0, CPU_FPU_AREA_SIZE);
    __asm__ volatile("fninit; fxsave %0" : "=m"(*(char (*)[CPU_FPU_AREA_SIZE])area) :: "memory");
}

void process_ctx_init(process_t *p)
{
    addrspace_t *as;

    if (!p)
        return;
    memset(&p->ctx, 0, sizeof(p->ctx));
    fpu_area_init(p->fpu_state);
    p->ctx.fpu_area = p->fpu_state;
    as = p->as;
    if (!as && p->group)
        as = p->group->as;
    if (!as)
        as = vmm_kernel_as();
    if (as)
        p->ctx.cr3 = as->pd_phys;
    else {
        uint32_t cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
        p->ctx.cr3 = cr3;
    }
}

static void setup_kstack(process_t *p, void (*trampoline)(void (*)(void)), void (*entry)(void))
{
    uint32_t *sp = (uint32_t *)p->kstack_top;
    /*
     * Playbook switch: callee-saved live in cpu_context_t; stack only needs
     * ret_eip (+ cdecl trampoline args below).
     *   [esp]=trampoline, [esp+4]=dummy_ret, [esp+8]=entry
     */
    process_ctx_init(p);
    /* Arm the overflow canary at the bottom of the stack (see process.h). */
    p->kstack_base[0] = PROC_KSTACK_CANARY;
    kstack_clear_seen(p->slot);
    /* Optional hardware watchpoint (cmdline kstackwatch=1): watch the *magic*
     * word of the stack's own heap header - only heap/corruption code touches
     * that address, so the #DB names the writer's EIP. */
    if (g_kstack_watch) {
        cpu_watch_write((uint32_t)(uintptr_t)&p->kstack_base[-1], 1);
        /* Self-test: this write MUST raise #DB, otherwise the guest debug
         * registers are not working and a silent "no hit" means nothing. */
        p->kstack_base[-1] = PROC_KSTACK_CANARY;
    }
    *--sp = (uint32_t)entry;
    *--sp = 0; /* dummy return for trampoline */
    *--sp = (uint32_t)trampoline; /* ret eip */
    p->ctx.esp = (uint32_t)(uintptr_t)sp;
    p->ctx.ebx = 0;
    p->ctx.esi = 0;
    p->ctx.edi = 0;
    p->ctx.ebp = 0;
    memset(&p->regs, 0, sizeof(p->regs));
    thread_regs_from_stack(p);
}

void thread_regs_from_stack(process_t *p)
{
    uint32_t *s;

    if (!p || !p->ctx.esp)
        return;
    s = (uint32_t *)(uintptr_t)p->ctx.esp;
    p->regs.eip = s[0];
    p->regs.ebx = p->ctx.ebx;
    p->regs.esi = p->ctx.esi;
    p->regs.edi = p->ctx.edi;
    p->regs.ebp = p->ctx.ebp;
    p->regs.esp = p->ctx.esp;
    p->regs.eflags = 0x202;
    p->regs.cs = 0x08;
    p->regs.ds = 0x10;
    p->regs.es = 0x10;
    p->regs.fs = 0x10;
    p->regs.gs = 0x10;
    p->regs.ss = 0x10;
}

void process_init(void)
{
    process_callbacks_init();
    spin_init(&g_proc_lock);
    memset(g_procs, 0, sizeof(g_procs));
    g_proc_freelist = NULL;
    g_exit_graveyard = NULL;
    memset(&g_proc_page, 0, sizeof(g_proc_page));
    g_proc_page.magic = PROC_PAGE_MAGIC;
    g_proc_page.seq = 0;
    g_proc_page_dirty = 1;
    g_proc_page_last_tick = 0;
}

/*
 * Is this thread still executing (or being switched away from) on any CPU?
 *
 * Reaping a zombie frees its kernel stack, so the block may be handed to
 * another thread or memset by the heap. That is only safe once no CPU is still
 * running on that stack - which is what this checks. Before this guard, a
 * thread that exits on CPU0 could have its stack freed by CPU1's reaper while
 * CPU0 was still inside context_switch(), which produced exactly the symptoms
 * of B2: a live thread resuming at a garbage EIP and kernel-stack headers
 * zeroed underneath their owner.
 */
static int proc_still_on_cpu(process_t *p)
{
    int n = cpu_count();

    if (n > CPU_MAX)
        n = CPU_MAX;
    for (int i = 0; i < n; i++) {
        cpu_t *c = cpu_get(i);

        if (c && c->current == p)
            return 1;
    }
    return 0;
}

void process_reap_graveyard(void)
{
    process_t *cur = process_current();
    uint32_t flags = process_table_lock_irqsave();
    process_t **pp = &g_exit_graveyard;

    while (*pp) {
        process_t *p = *pp;
        /* Skip: ourselves, anything a CPU still points at, and anything that
         * ran in the current tick (it may still be inside context_switch()). */
        if (p == cur || proc_still_on_cpu(p) ||
            irq_timer_ticks() <= p->last_run_tick) {
            pp = &p->free_next;
            continue;
        }
        *pp = p->free_next;
        p->free_next = NULL;
        process_push_freelist(p);
    }
    process_table_unlock_irqrestore(flags);
}

proc_page_t *process_page_get(void)
{
    return &g_proc_page;
}

void process_snapshot_mark_dirty(void)
{
    g_proc_page_dirty = 1;
}

static void process_wake_proc_waiters(uint32_t gen)
{
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        if (!p || p->state != PROC_SUSPENDED || p->proc_wait_gen == 0)
            continue;
        if (gen != p->proc_wait_gen)
            process_wake(p);
    }
}

void process_snapshot_publish(void)
{
    uint64_t now = scheduler_tick_count();
    uint32_t count = 0;
    uint32_t filled = 0;
    uint32_t used_ram;
    uint32_t free_ram;
    int was_dirty = g_proc_page_dirty;

    /*
     * Only republish when the table changed, or the previous sample is stale.
     * Callers (SYS_PROC_MAP / PROC_LIST) invoke this on demand - not per-yield.
     */
    if (!was_dirty && g_proc_page_last_tick != 0 &&
        now - g_proc_page_last_tick < 16)
        return;

    free_ram = (uint32_t)heap_free();
    used_ram = bootmem_total_ram();
    if (used_ram < free_ram)
        used_ram = (uint32_t)heap_used();
    else
        used_ram -= free_ram;

    g_proc_page.seq++; /* odd = write in progress */
    __asm__ volatile("" ::: "memory");

    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        if (!p || p->state == PROC_UNUSED)
            continue;
        /* Skip unreaped zombies - they clutter Activity Monitor as "Zombie". */
        if (p->state == PROC_ZOMBIE)
            continue;
        if (p->is_idle || p->group)
            continue;
        if (filled < PROC_PAGE_MAX) {
            proc_page_entry_t *dst = &g_proc_page.entries[filled++];
            uint64_t ticks = p->cpu_ticks;
            uint32_t stacks = process_stack_bytes(p);

            for (int j = 0; j < PROC_MAX; j++) {
                process_t *th = g_procs[j];
                if (!th || th->group != p || th->state == PROC_UNUSED)
                    continue;
                ticks += th->cpu_ticks;
                stacks += process_stack_bytes(th);
            }

            memset(dst, 0, sizeof(*dst));
            dst->pid = p->pid;
            dst->ppid = p->ppid;
            dst->state = (uint32_t)process_group_state(p);
            dst->is_user = (uint32_t)p->is_user;
            dst->thread_count = process_group_thread_count(p);
            dst->cpu_ticks = ticks;
            dst->uptime_ticks = process_uptime_ticks(p, now);
            dst->stack_bytes = stacks;
            dst->image_bytes = p->image_bytes;
            dst->vma_bytes = process_vma_bytes(p);
            dst->mem_bytes = process_mem_bytes(p) + (stacks - process_stack_bytes(p));
            strncpy(dst->name, p->name, sizeof(dst->name) - 1);
        }
        count++;
    }

    g_proc_page.count = filled;
    /* Drop stale rows from the previous sample (count may have shrunk). */
    if (filled < PROC_PAGE_MAX)
        memset(&g_proc_page.entries[filled], 0,
               (size_t)(PROC_PAGE_MAX - filled) * sizeof(g_proc_page.entries[0]));
    g_proc_page.process_count = count;
    g_proc_page.uptime_ticks = now;
    g_proc_page.total_cpu_ticks = process_sum_cpu_ticks();
    g_proc_page.idle_ticks = scheduler_idle_ticks();
    g_proc_page.used_ram_bytes = used_ram;
    g_proc_page.free_ram_bytes = free_ram;
    g_proc_page.total_ram_bytes = bootmem_total_ram();
    if (was_dirty) {
        g_proc_page.generation++;
        process_wake_proc_waiters(g_proc_page.generation);
    }

    __asm__ volatile("" ::: "memory");
    g_proc_page.seq++; /* even = stable */
    g_proc_page_dirty = 0;
    g_proc_page_last_tick = now;
}

process_t *process_current(void)
{
    return cpu_current()->current;
}

/* One-shot reporting bitset: a broken canary would otherwise log every tick. */
static uint32_t g_kstack_seen_bits[PROC_MAX / 32];
static int g_kstack_fatal;

void process_kstack_set_watch(int on)
{
    g_kstack_watch = on ? 1 : 0;
    /* Applies to the next armed stack; disable immediately when turning off. */
    if (!g_kstack_watch)
        cpu_watch_write(0, 0);
}

void process_kstack_set_fatal(int on)
{
    g_kstack_fatal = on ? 1 : 0;
}

int process_kstack_fatal(void)
{
    return g_kstack_fatal;
}

static int kstack_seen(int slot)
{
    if (slot < 0 || slot >= PROC_MAX)
        return 0;
    return (g_kstack_seen_bits[slot >> 5] & (1u << (slot & 31))) != 0;
}

static void kstack_mark_seen(int slot)
{
    if (slot < 0 || slot >= PROC_MAX)
        return;
    g_kstack_seen_bits[slot >> 5] |= (1u << (slot & 31));
}

static void kstack_clear_seen(int slot)
{
    if (slot < 0 || slot >= PROC_MAX)
        return;
    g_kstack_seen_bits[slot >> 5] &= ~(1u << (slot & 31));
}

/*
 * True when [addr, addr+len) touches any live kernel stack.
 *
 * The graphics/driver path maps kernel buffers into a user address space at
 * their identity VA (vmm_map_buf_user). A single wrong length there exposes
 * unrelated kernel heap - including other threads' kernel stacks - to ring 3.
 * Callers must refuse the mapping instead of guessing.
 */
int process_kstack_overlaps(uint32_t addr, size_t len)
{
    process_t **tab = process_table();
    uint32_t lo = addr;
    uint32_t hi = addr + (uint32_t)len;

    if (hi < lo)
        hi = 0xFFFFFFFFu;
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *q = tab[i];
        uint32_t kb, kt;

        if (!q || q->state == PROC_UNUSED || !q->kstack_base)
            continue;
        kb = (uint32_t)(uintptr_t)q->kstack_base;
        kt = q->kstack_top;
        if (kt <= kb)
            continue;
        if (lo < kt && hi > kb)
            return 1;
    }
    return 0;
}

int process_kstack_ok(process_t *p)
{
    uint32_t low, high, sp = 0;

    if (!p || !p->kstack_base || !p->kstack_top)
        return -1;
    low = (uint32_t)(uintptr_t)p->kstack_base;
    high = p->kstack_top;
    if (high <= low || (high - low) != PROC_KSTACK_SIZE)
        return -1;
    if (p->kstack_base[0] != PROC_KSTACK_CANARY)
        return -1;
    /* Only the running thread has a meaningful ESP on this CPU. */
    if (p == process_current()) {
        __asm__ volatile("mov %%esp, %0" : "=r"(sp));
        if (sp <= low + PROC_KSTACK_ESP_MARGIN || sp > high)
            return -1;
    }
    return 0;
}

int process_kstack_report(process_t *p, const char *where)
{
    process_t *lead;
    uint32_t sp = 0;

    if (!p)
        return 0;
    if (process_kstack_ok(p) == 0)
        return 0;
    /*
     * A destroyed canary means something outside this stack wrote into it.
     * Report once per thread slot (this is checked every tick and at every
     * syscall boundary) and never hide the first hit.
     */
    if (kstack_seen(p->slot))
        return 0;
    kstack_mark_seen(p->slot);

    __asm__ volatile("mov %%esp, %0" : "=r"(sp));
    lead = process_leader(p);
    kerr("[kstack] CORRUPT tid=%u name=%s where=%s base=0x%x top=0x%x esp=0x%x "
         "canary=0x%x w1=0x%x below=0x%x,0x%x ustack=0x%x+%u image=0x%x+%u\n",
         (uint32_t)p->tid, p->name[0] ? p->name : "?", where ? where : "?",
         (uint32_t)(uintptr_t)p->kstack_base, p->kstack_top, sp,
         p->kstack_base[0], p->kstack_base[1], p->kstack_base[-1],
         p->kstack_base[-2],
         lead ? (uint32_t)(uintptr_t)lead->ustack_base : 0u,
         lead ? lead->ustack_size : 0u,
         lead ? (uint32_t)(uintptr_t)lead->image_pages : 0u,
         lead ? (uint32_t)(lead->image_npages * PAGE_SIZE) : 0u);
    if (g_kstack_fatal) {
        kpanic("kstack corruption tid=%u name=%s where=%s base=0x%x top=0x%x esp=0x%x",
               (uint32_t)p->tid, p->name[0] ? p->name : "?",
               where ? where : "?", (uint32_t)(uintptr_t)p->kstack_base,
               p->kstack_top, sp);
    }
    {
        size_t bsz = 0;
        uint32_t bmagic = 0;
        uint32_t blocks = 0;
        uint32_t used = 0;
        uint32_t bad;
        int ok = heap_block_info(p->kstack_base, &bsz, &bmagic);

        bad = heap_audit(&blocks, &used);
        kerr("[kstack] heap hdr: ok=%d size=0x%x magic=0x%x (USED=0x%x FREE=0x%x) "
             "audit=%u blocks=%u used=%u overruns=%u double_frees=%u\n",
             ok, (uint32_t)bsz, bmagic, 0xA110C001u, 0xF4EEB10Cu, bad, blocks,
             used, heap_overruns(), heap_double_frees());
        {
            uint32_t pa = 0, ps = 0, pm = 0, va = 0, vs = 0, vm = 0;
            if (heap_report_neighbours(p->kstack_base, &pa, &ps, &pm, &va, &vs,
                                       &vm))
                kerr("[kstack] prev block=0x%x size=0x%x magic=0x%x | victim "
                     "block=0x%x size=0x%x magic=0x%x\n",
                     pa, ps, pm, va, vs, vm);
            else
                kerr("[kstack] block not found in heap chain (chain broken)\n");
        }
        /* Aliases: is this page mapped into anyone's user address space? */
        {
            process_t **tab = process_table();
            uint32_t base_pa = (uint32_t)(uintptr_t)p->kstack_base & ~4095u;

            for (int i = 0; i < PROC_MAX; i++) {
                process_t *q = tab[i];
                process_t *lead;
                uint32_t vas[4];
                int n;

                if (!q || q->state == PROC_UNUSED)
                    continue;
                lead = process_leader(q);
                if (!lead || !lead->as)
                    continue;
                n = vmm_find_phys_mappings(lead->as, base_pa, vas, 4);
                if (n > 0)
                    kerr("[kstack] ALIAS: pid=%u maps stack page 0x%x at va=0x%x "
                         "(count=%d)\n",
                         (uint32_t)lead->pid, base_pa, vas[0], n);
            }
        }
    }
    return 1;
}

void process_set_current(process_t *p)
{
    cpu_t *c = cpu_current();
    c->current = p;
    if (p)
        p->cpu = c->id;
}

process_t **process_table(void) { return g_procs; }

process_t *process_get(pid_t pid)
{
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        if (p && p->state != PROC_UNUSED && p->pid == pid && !p->group)
            return p;
    }
    return NULL;
}

process_t *process_by_tid(pid_t tid)
{
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        if (p && p->state != PROC_UNUSED && p->tid == tid)
            return p;
    }
    return NULL;
}

static process_t *thread_get(pid_t tid)
{
    return process_by_tid(tid);
}

pid_t process_create(const char *name, void (*entry)(void))
{
    process_t *p = alloc_process(name, 0, 0);
    if (!p)
        return -1;
    p->is_user = 0;
    p->user_entry = NULL;
    setup_kstack(p, process_trampoline, entry);
    /* CREATE observers: kernel thread (kdump/supervisor style drivers care). */
    process_callbacks_create(p, process_current() ? process_current()->pid : 0);
    return p->pid;
}

pid_t process_create_user(const char *name, void (*entry)(void))
{
    return process_create_user_stack(name, entry, 0);
}

pid_t process_create_user_stack(const char *name, void (*entry)(void),
                                uint32_t stack_bytes)
{
    process_t *p = alloc_process(name, 1, stack_bytes);
    if (!p)
        return -1;
    p->is_user = 1;
    p->user_entry = entry;
    p->as = addrspace_create();
    if (!p->as || process_map_ustack(p) < 0) {
        process_teardown_user_mem(p);
        process_release_fds(p);
        {
            uint32_t flags = process_table_lock_irqsave();
            int slot = p->slot;
            if (slot >= 0 && slot < PROC_MAX && g_procs[slot] == p)
                g_procs[slot] = NULL;
            p->state = PROC_UNUSED;
            p->slot = -1;
            process_push_freelist(p);
            process_table_unlock_irqrestore(flags);
        }
        return -1;
    }
    /*
     * Hard-pin user/GUI to BSP. Smoke-tested: affinity=-1 → intermittent
     * #UD (vector 6) in window-manager during present/input. DisplayController uses
     * klock_disp, but provider/virtio paths are not fully SMP-safe yet.
     * Revisit when display is proven multi-CPU. Soft home stays BSP.
     */
    p->home_cpu = 0;
    p->cpu_affinity = 0;
    p->priority = PROC_PRIO_DEF;
    setup_kstack(p, user_trampoline, entry);
    process_callbacks_create(p, process_current() ? process_current()->pid : 0);
    return p->pid;
}

pid_t process_getpid(void)
{
    process_t *lead = process_leader(process_current());
    return lead ? lead->pid : 0;
}

pid_t process_getppid(void)
{
    process_t *lead = process_leader(process_current());
    return lead ? lead->ppid : 0;
}

pid_t process_gettid(void)
{
    process_t *cur = process_current();
    return cur ? cur->tid : 0;
}

/*
 * Per-process thread cap tracks online HW threads (cores/SMT).
 * Clamped to [1, PROC_THREADS_HARD_MAX]; scheduler runs up to cpu_count()
 * threads truly in parallel.
 */
int process_clamp_priority(int prio)
{
    if (prio < PROC_PRIO_MIN)
        return PROC_PRIO_MIN;
    if (prio > PROC_PRIO_MAX)
        return PROC_PRIO_MAX;
    return prio;
}

int process_set_priority(pid_t tid, int prio)
{
    process_t *p = tid ? process_by_tid(tid) : process_current();

    if (!p)
        return -1;
    p->priority = process_clamp_priority(prio);
    return p->priority;
}

int process_get_priority(pid_t tid)
{
    process_t *p = tid ? process_by_tid(tid) : process_current();

    return p ? p->priority : -1;
}

int process_threads_max(void)
{
    int n = smp_cpu_count();

    if (n < 1)
        n = 1;
    if (n > PROC_THREADS_HARD_MAX)
        n = PROC_THREADS_HARD_MAX;
    return n;
}

pid_t process_thread_create(void (*entry)(void *), void *arg)
{
    process_t *cur = process_current();
    process_t *lead;
    process_t *t;
    int cfd;
    int cap;
    int idx;

    if (!cur || !entry)
        return (pid_t)-EINVAL;
    lead = process_leader(cur);
    if (!lead || !lead->is_user)
        return (pid_t)-EPERM;
    cap = process_threads_max();
    if (process_count_threads(lead) >= cap)
        return (pid_t)-EAGAIN;

    t = alloc_process(lead->name, 1,
                      lead->ustack_size ? lead->ustack_size : PROC_USTACK_DEFAULT);
    if (!t)
        return (pid_t)-ENOMEM;

    /* Drop console fds opened by alloc_process - share leader resources. */
    process_release_fds(t);

    t->group = lead;
    t->tid = t->pid;
    t->ppid = lead->ppid;
    t->is_user = 1;
    t->as = lead->as; /* share leader address space */
    if (process_map_ustack(t) < 0) {
        process_release_fds(t);
        {
            uint32_t flags = process_table_lock_irqsave();
            process_push_freelist(t);
            process_table_unlock_irqrestore(flags);
        }
        return (pid_t)-ENOMEM;
    }
    t->user_entry = (void (*)(void))(uintptr_t)entry;
    t->thread_arg = arg;
    t->thread_detached = 0;
    t->join_tid = 0;
    /* Fairness / soft-home seed among siblings (includes this new thread). */
    idx = process_count_threads(lead) - 1;
    if (idx < 0)
        idx = 0;
    /* Inherit leader hard pin (BSP) until display is SMP-safe. */
    t->cpu_affinity = lead->cpu_affinity;
    t->home_cpu = lead->home_cpu >= 0 ? lead->home_cpu : 0;
    t->last_run_tick = (uint64_t)(idx % (smp_cpu_count() > 0 ? smp_cpu_count() : 1));
    t->uid = lead->uid;
    t->euid = lead->euid;
    t->image_bytes = 0;
    strncpy(t->cwd, lead->cwd, sizeof(t->cwd) - 1);
    memset(&t->env, 0, sizeof(t->env));
    memset(&t->argv, 0, sizeof(t->argv));
    memset(t->vmas, 0, sizeof(t->vmas));

    /* Keep stdin/out/err usable via leader lookup; no private console. */
    (void)cfd;

    setup_kstack(t, user_thread_trampoline, (void (*)(void))(uintptr_t)entry);
    process_snapshot_mark_dirty();
    smp_reschedule_others();
    return t->tid;
}

void process_thread_exit(int code)
{
    process_t *cur = process_current();

    if (!cur)
        return;

    /* Main thread exit tears down the whole process. */
    if (!cur->group) {
        process_exit(code);
        return;
    }

    cur->exit_code = code;
    cur->kill_pending = 0;
    cur->state = PROC_ZOMBIE;
    cur->cpu = -1;
    scheduler_ready_dirty();
    process_wake_joiners(cur->tid);
    if (cur->thread_detached) {
        uint32_t flags = process_table_lock_irqsave();
        int slot = cur->slot;
        if (slot >= 0 && slot < PROC_MAX && g_procs[slot] == cur)
            g_procs[slot] = NULL;
        cur->state = PROC_UNUSED;
        cur->slot = -1;
        cur->free_next = g_exit_graveyard;
        g_exit_graveyard = cur;
        process_table_unlock_irqrestore(flags);
    }
    process_snapshot_mark_dirty();
    schedule();
    for (;;)
        __asm__ volatile("hlt");
}

long process_thread_join(pid_t tid, int *status_out)
{
    process_t *cur = process_current();
    process_t *lead;
    process_t *t;

    if (!cur || tid <= 0)
        return -EINVAL;
    lead = process_leader(cur);
    t = thread_get(tid);
    if (!t || process_leader(t) != lead)
        return -ESRCH;
    if (t == cur)
        return -EINVAL;
    if (t->thread_detached)
        return -EINVAL;

    while (t->state != PROC_ZOMBIE && t->state != PROC_UNUSED) {
        cur->join_tid = tid;
        process_block(~(uint64_t)0);
        schedule();
        cur->join_tid = 0;
        if (cur->kill_pending)
            return -EINTR;
        t = thread_get(tid);
        if (!t)
            return -ESRCH;
    }

    if (status_out)
        *status_out = t->exit_code;
    if (t->state == PROC_ZOMBIE)
        process_clear_slot(t);
    return 0;
}

long process_thread_detach(pid_t tid)
{
    process_t *cur = process_current();
    process_t *lead;
    process_t *t;

    if (!cur || tid <= 0)
        return -EINVAL;
    lead = process_leader(cur);
    t = thread_get(tid);
    if (!t || process_leader(t) != lead)
        return -ESRCH;
    t->thread_detached = 1;
    if (t->state == PROC_ZOMBIE)
        process_clear_slot(t);
    return 0;
}

pid_t process_waitpid(pid_t pid, int *status_out, int options)
{
    int found_child = 0;
    process_t *cur = process_leader(process_current());
    (void)options;

    if (!cur)
        return -ESRCH;

    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        pid_t child_pid;

        if (!p || p->state == PROC_UNUSED || p->group || p->ppid != cur->pid)
            continue;
        if (pid > 0 && p->pid != pid)
            continue;

        found_child = 1;
        if (p->state != PROC_ZOMBIE)
            continue;

        child_pid = p->pid;
        if (status_out)
            *status_out = p->exit_code;
        process_release_fds(p);
        process_clear_slot(p);
        return child_pid;
    }

    if (!found_child)
        return -ECHILD;
    return 0;
}

void process_exit(int code)
{
    pid_t pid;
    process_t *cur = process_current();
    process_t *lead;

    if (!cur)
        return;

    /* Secondary thread: SYS_EXIT still ends the whole process. */
    lead = process_leader(cur);
    if (cur->group && lead && lead != cur) {
        /* Ask leader to exit; if we are not on leader stack, kill group here. */
        for (int i = 0; i < PROC_MAX; i++) {
            process_t *t = g_procs[i];
            if (!t || t == cur || t->state == PROC_UNUSED)
                continue;
            if (t == lead || t->group == lead)
                process_kill_thread_slot(t, code);
        }
    } else {
        for (int i = 0; i < PROC_MAX; i++) {
            process_t *t = g_procs[i];
            if (!t || t == cur || t->state == PROC_UNUSED)
                continue;
            if (t->group == cur)
                process_kill_thread_slot(t, code);
        }
        lead = cur;
    }

    pid = lead->pid;
    sync_cleanup_process(pid);
    process_release_fds(lead);
    process_free_windows(pid);
    process_free_console(pid);
    process_teardown_user_mem(lead);
    lead->exit_code = code;
    lead->kill_pending = 0;
    cur->exit_code = code;
    cur->kill_pending = 0;

    if (cur != lead) {
        uint32_t flags = process_table_lock_irqsave();
        int slot = cur->slot;
        if (slot >= 0 && slot < PROC_MAX && g_procs[slot] == cur)
            g_procs[slot] = NULL;
        cur->state = PROC_UNUSED;
        cur->slot = -1;
        cur->cpu = -1;
        cur->free_next = g_exit_graveyard;
        g_exit_graveyard = cur;
        process_table_unlock_irqrestore(flags);
    }

    if (lead->ppid == 0) {
        uint32_t flags = process_table_lock_irqsave();
        int slot = lead->slot;
        if (slot >= 0 && slot < PROC_MAX && g_procs[slot] == lead)
            g_procs[slot] = NULL;
        lead->state = PROC_UNUSED;
        lead->slot = -1;
        lead->cpu = -1;
        lead->free_next = g_exit_graveyard;
        g_exit_graveyard = lead;
        process_table_unlock_irqrestore(flags);
    } else {
        lead->state = PROC_ZOMBIE;
        lead->cpu = -1;
    }
    /* EXIT observers see the code and the name while the slot still exists. */
    process_callbacks_exit(lead, code);
    process_snapshot_mark_dirty();
    process_snapshot_publish();
    scheduler_on_exit(lead);
    schedule();
    for (;;)
        __asm__ volatile("hlt");
}

int process_kill(pid_t pid)
{
    process_t *p = process_get(pid);
    process_t *cur = process_current();

    if (!p || p->state == PROC_UNUSED || p->state == PROC_ZOMBIE)
        return -ESRCH;
    if (!p->is_user)
        return -EPERM; /* kernel threads only exit themselves */

    /* Terminating a process is an *open for TERMINATE*: a driver may veto it
     * (self-protection) or narrow it away. Killing yourself is exempt. */
    {
        uint32_t access = PROCESS_ACCESS_TERMINATE;

        if (process_leader(cur) != p) {
            int rc = process_callbacks_open(&access, p);

            if (rc < 0)
                return rc;
            if (!(access & PROCESS_ACCESS_TERMINATE))
                return -EACCES;
        }
    }

    if (process_leader(cur) == p)
        process_exit(137);

    for (int i = 0; i < PROC_MAX; i++) {
        process_t *t = g_procs[i];
        if (!t || t == p || t->state == PROC_UNUSED)
            continue;
        if (t->group == p)
            process_kill_thread_slot(t, 137);
    }

    /* Running on another CPU - ask it to exit at next schedule point. */
    if (p->state == PROC_RUNNING && p->cpu >= 0 && p->cpu != cpu_id()) {
        cpu_t *remote = cpu_get(p->cpu);
        p->kill_pending = 1;
        if (remote)
            lapic_send_ipi(remote->apic_id, LAPIC_IPI_VECTOR);
        smp_reschedule_others();
        return 0;
    }
    sync_cleanup_process(p->pid);
    process_release_fds(p);
    process_free_windows(p->pid);
    process_free_console(p->pid);
    process_teardown_user_mem(p);
    p->exit_code = 137;
    if (p->ppid == 0) {
        uint32_t flags = process_table_lock_irqsave();
        int slot = p->slot;
        if (slot >= 0 && slot < PROC_MAX && g_procs[slot] == p)
            g_procs[slot] = NULL;
        p->state = PROC_UNUSED;
        p->slot = -1;
        p->free_next = g_exit_graveyard;
        g_exit_graveyard = p;
        process_table_unlock_irqrestore(flags);
    } else {
        p->state = PROC_ZOMBIE;
    }
    process_callbacks_exit(p, 137);
    process_snapshot_mark_dirty();
    process_snapshot_publish();
    return 0;
}

void process_account_tick(process_t *p)
{
    if (!p || p->state == PROC_UNUSED || p->is_idle)
        return;
    p->cpu_ticks++;
}

int process_list_range(proc_list_entry_t *out, size_t max_entries, size_t skip)
{
    uint64_t now_ticks = scheduler_tick_count();
    size_t total = 0;
    size_t filled = 0;

    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];

        if (!p || p->state == PROC_UNUSED || p->group)
            continue;
        if (p->is_idle)
            continue;

        if (total >= skip && out && filled < max_entries) {
            proc_list_entry_t *dst = &out[filled++];
            uint64_t ticks = p->cpu_ticks;
            uint32_t stacks = process_stack_bytes(p);

            for (int j = 0; j < PROC_MAX; j++) {
                process_t *th = g_procs[j];
                if (!th || th->group != p || th->state == PROC_UNUSED)
                    continue;
                ticks += th->cpu_ticks;
                stacks += process_stack_bytes(th);
            }

            memset(dst, 0, sizeof(*dst));
            dst->pid = p->pid;
            dst->ppid = p->ppid;
            dst->state = (uint32_t)process_group_state(p);
            dst->is_user = (uint32_t)p->is_user;
            dst->thread_count = process_group_thread_count(p);
            dst->cpu_ticks = ticks;
            dst->uptime_ticks = process_uptime_ticks(p, now_ticks);
            dst->stack_bytes = stacks;
            dst->image_bytes = p->image_bytes;
            dst->vma_bytes = process_vma_bytes(p);
            dst->mem_bytes = process_mem_bytes(p) + (stacks - process_stack_bytes(p));
            strncpy(dst->name, p->name, sizeof(dst->name) - 1);
        }
        total++;
    }

    return (int)total;
}

int process_list(proc_list_entry_t *out, size_t max_entries)
{
    return process_list_range(out, max_entries, 0);
}

int process_stat(pid_t pid, proc_stat_t *out)
{
    process_t *p;
    uint64_t now_ticks = scheduler_tick_count();
    uint64_t ticks;
    uint32_t stacks;

    if (!out)
        return -EFAULT;

    p = pid > 0 ? process_get(pid) : process_leader(process_current());
    if (!p || p->state == PROC_UNUSED)
        return -ESRCH;
    p = process_leader(p);
    if (!p)
        return -ESRCH;

    /*
     * A process stat is "opening the process for QUERY": drivers get a say
     * here (PROCESS_ACCESS_QUERY), exactly like an object open callback. A
     * self-query is never filtered - a process may always read itself, or a
     * driver could lock the shell out of `ps`.
     */
    {
        process_t *cur = process_current();
        uint32_t access = PROCESS_ACCESS_QUERY;

        if (!cur || process_leader(cur) != p) {
            int rc = process_callbacks_open(&access, p);

            if (rc < 0)
                return rc;
            if (!(access & PROCESS_ACCESS_QUERY))
                return -EACCES;
        }
    }

    ticks = p->cpu_ticks;
    stacks = process_stack_bytes(p);
    for (int j = 0; j < PROC_MAX; j++) {
        process_t *th = g_procs[j];
        if (!th || th->group != p || th->state == PROC_UNUSED)
            continue;
        ticks += th->cpu_ticks;
        stacks += process_stack_bytes(th);
    }

    memset(out, 0, sizeof(*out));
    out->pid = p->pid;
    out->ppid = p->ppid;
    out->state = (uint32_t)process_group_state(p);
    out->is_user = (uint32_t)p->is_user;
    out->thread_count = process_group_thread_count(p);
    out->cpu_ticks = ticks;
    out->start_ticks = p->start_ticks;
    out->uptime_ticks = process_uptime_ticks(p, now_ticks);
    out->stack_bytes = stacks;
    out->image_bytes = p->image_bytes;
    out->vma_bytes = process_vma_bytes(p);
    out->mem_bytes = process_mem_bytes(p) + (stacks - process_stack_bytes(p));
    strncpy(out->name, p->name, sizeof(out->name) - 1);
    return 0;
}

int process_sysinfo(sys_info_t *out)
{
    if (!out)
        return -EFAULT;

    memset(out, 0, sizeof(*out));
    out->uptime_ticks = scheduler_tick_count();
    out->total_cpu_ticks = process_sum_cpu_ticks();
    out->idle_ticks = scheduler_idle_ticks();
    out->free_ram_bytes = (uint32_t)heap_free();
    out->total_ram_bytes = bootmem_total_ram();
    if (out->total_ram_bytes < out->free_ram_bytes)
        out->used_ram_bytes = (uint32_t)heap_used();
    else
        out->used_ram_bytes = out->total_ram_bytes - out->free_ram_bytes;

    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = g_procs[i];
        if (p && p->state != PROC_UNUSED && !p->is_idle && !p->group)
            out->process_count++;
    }

    {
        sched_stats_t st;
        scheduler_stats(&st);
        out->ctx_switches = st.ctx_switches;
        out->runnable = st.runnable;
        out->tick_us = st.tick_us;
    }

    return 0;
}

int process_alloc_fd(process_t *p, int vfs_fd)
{
    p = process_leader(p);
    if (!p)
        return -1;
    for (int i = 0; i < VFS_MAX_FD; i++) {
        if (p->fds[i] < 0) {
            p->fds[i] = vfs_fd;
            return i;
        }
    }
    return -1;
}

int process_alloc_sock_fd(process_t *p, int sock_id)
{
    p = process_leader(p);
    if (!p)
        return -1;
    for (int i = 0; i < VFS_MAX_FD; i++) {
        if (p->fds[i] < 0) {
            p->fds[i] = PROC_FD_MAKE_SOCK(sock_id);
            return i;
        }
    }
    return -1;
}

int process_alloc_epoll_fd(process_t *p, int epoll_id)
{
    p = process_leader(p);
    if (!p)
        return -1;
    for (int i = 0; i < VFS_MAX_FD; i++) {
        if (p->fds[i] < 0) {
            p->fds[i] = PROC_FD_MAKE_EPOLL(epoll_id);
            return i;
        }
    }
    return -1;
}

int process_lookup_fd(process_t *p, int user_fd)
{
    p = process_leader(p);
    if (!p || user_fd < 0 || user_fd >= VFS_MAX_FD)
        return -1;
    return p->fds[user_fd];
}

void process_free_fd(process_t *p, int user_fd)
{
    p = process_leader(p);
    if (!p || user_fd < 0 || user_fd >= VFS_MAX_FD)
        return;
    p->fds[user_fd] = -1;
}
