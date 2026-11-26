#include <kernel/syscall.h>
#include <kernel/process.h>
#include <kernel/log.h>
#include <kernel/env.h>
#include <kernel/argv.h>
#include <kernel/exec.h>
#include <kernel/contracts/display.h>
#include <kernel/service.h>
#include <kernel/scheduler.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/vfs.h>
#include <kernel/vfs_api.h>
#include <kernel/errno.h>
#include <kernel/mm.h>
#include <kernel/module.h>
#include <kernel/netif.h>
#include <kernel/socket.h>
#include <kernel/epoll.h>
#include <kernel/uaccess.h>
#include <kernel/string.h>
#include <drivers/console/serial.h>
#include <drivers/driver.h>
#include <drivers/vfs/fs.h>
#include <arch/x86/cpu.h>
#include <user/input.h>
#include <user/disp.h>
#include <kernel/heap.h>
#include <kernel/proc_mem.h>
#include <drivers/input/mouse.h>
#include <drivers/input/keyboard.h>

typedef struct {
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t int_no, err_code;
    uint32_t eip, cs, eflags;
} regs_t;

/* Log setup-ish calls (not per-frame YIELD/INPUT probes). */
static int sys_log_interesting(long n)
{
    return n == SYS_SPAWN || n == SYS_KILL || n == SYS_SERVICE_START ||
           n == SYS_SERVICE_STOP || n == SYS_CONSOLE_SHOW;
}

static const char *fs_proc_name(void)
{
    process_t *p = process_current();
    return (p && p->name[0]) ? p->name : "?";
}

static void fs_log_ret(const char *op, long ret)
{
    if (ret >= 0)
        return;
    /* ENOENT is a normal probe result (optional configs, path_exists, etc.).
     * Logging it every theme poll floods the serial console. */
    if (ret == -ENOENT)
        return;

    klog("[fs] ");
    klog(fs_proc_name());
    klog(" ");
    klog(op);
    klog(" -> err=");
    serial_print_uint((uint32_t)(-ret));
    klog("\n");
}

void syscall_isr_handler(regs_t *r)
{
    static int s_log_left = 64;
    long n = (long)r->eax;
    int log = (s_log_left > 0 && sys_log_interesting(n));

    if (log) {
        process_t *p = process_current();
        klog("[sys] ");
        klog(p && p->name[0] ? p->name : "?");
        klog(" nr=");
        serial_print_uint((uint32_t)n);
        klog(" a1=");
        serial_print_hex((uint32_t)r->ebx);
        klog("\n");
    }

    r->eax = (uint32_t)syscall_dispatch(
        n,
        (long)r->ebx,
        (long)r->ecx,
        (long)r->edx,
        (long)r->esi,
        (long)r->edi);

    if (log) {
        klog("[sys] -> ret=");
        serial_print_hex(r->eax);
        klog("\n");
        s_log_left--;
    }
}

/* Collapse ".", "..", and duplicate slashes into an absolute path. */
static int path_normalize(char *path)
{
    char out[VFS_PATH_MAX];
    char *parts[64];
    int nparts = 0;
    char *p;
    size_t i, len;

    if (!path || path[0] != '/')
        return -1;

    len = strlen(path);
    if (len >= VFS_PATH_MAX)
        return -1;

    {
        char tmp[VFS_PATH_MAX];
        strcpy(tmp, path);
        p = tmp;
        while (*p) {
            char *start;
            while (*p == '/')
                p++;
            if (!*p)
                break;
            start = p;
            while (*p && *p != '/')
                p++;
            if (*p)
                *p++ = 0;
            if (strcmp(start, ".") == 0)
                continue;
            if (strcmp(start, "..") == 0) {
                if (nparts > 0)
                    nparts--;
                continue;
            }
            if (nparts >= (int)(sizeof(parts) / sizeof(parts[0])))
                return -1;
            parts[nparts++] = start;
        }
        out[0] = '/';
        out[1] = 0;
        for (i = 0; i < (size_t)nparts; i++) {
            size_t ol = strlen(out);
            size_t pl = strlen(parts[i]);
            if (ol + (out[1] ? 1u : 0u) + pl + 1 >= sizeof(out))
                return -1;
            if (out[1] != 0) {
                out[ol] = '/';
                memcpy(out + ol + 1, parts[i], pl + 1);
            } else {
                memcpy(out + 1, parts[i], pl + 1);
            }
        }
        strcpy(path, out);
    }
    return 0;
}

static int resolve_path(process_t *p, const char *in, char *out, size_t outsz)
{
    size_t cl, il, n;

    p = process_leader(p);
    if (!p || !in || !out || outsz < 2)
        return -1;
    if (in[0] == '/') {
        if (strlen(in) >= outsz)
            return -1;
        strcpy(out, in);
    } else {
        cl = strlen(p->cwd);
        il = strlen(in);
        if (strcmp(p->cwd, "/") == 0) {
            n = 1 + il + 1;
            if (n > outsz)
                return -1;
            out[0] = '/';
            memcpy(out + 1, in, il + 1);
        } else {
            n = cl + 1 + il + 1;
            if (n > outsz)
                return -1;
            memcpy(out, p->cwd, cl);
            out[cl] = '/';
            memcpy(out + cl + 1, in, il + 1);
        }
    }
    return path_normalize(out);
}

static long do_exit(long code)
{
    process_exit((int)code);
    return 0;
}

static long do_read(long fd, long buf, long count)
{
    process_t *p = process_current();
    char tmp[256];
    long total = 0;
    int enc;
    long ret;

    if (!p || count < 0) {
        fs_log_ret("read", -1);
        return -1;
    }
    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0) {
        fs_log_ret("read", -1);
        return -1;
    }

    if (PROC_FD_IS_SOCK(enc)) {
        char kbuf[1472];
        ssize_t n;
        size_t want = (size_t)count;
        if (want > sizeof(kbuf))
            want = sizeof(kbuf);
        n = sock_recvfrom(PROC_FD_SOCK_ID(enc), kbuf, want, 0, NULL);
        if (n < 0) {
            fs_log_ret("read", n);
            return n;
        }
        if (copy_to_user((void *)buf, kbuf, (size_t)n) < 0) {
            fs_log_ret("read", -EFAULT);
            return -EFAULT;
        }
        fs_log_ret("read", n);
        return n;
    }

    while (total < count) {
        size_t chunk = (size_t)(count - total);
        ssize_t n;
        if (chunk > sizeof(tmp))
            chunk = sizeof(tmp);
        n = vfs_read(enc, tmp, chunk);
        if (n < 0) {
            ret = total > 0 ? total : -1;
            fs_log_ret("read", ret);
            return ret;
        }
        if (n == 0)
            break;
        if (copy_to_user((void *)(buf + total), tmp, (size_t)n) < 0) {
            fs_log_ret("read", -1);
            return -1;
        }
        total += n;
        if ((size_t)n < chunk)
            break;
    }
    fs_log_ret("read", total);
    return total;
}

static long do_write(long fd, long buf, long count)
{
    process_t *p = process_current();
    char tmp[256];
    long total = 0;
    int enc;
    long ret;

    if (!p || count < 0) {
        fs_log_ret("write", -1);
        return -1;
    }
    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0) {
        fs_log_ret("write", -1);
        return -1;
    }

    if (PROC_FD_IS_SOCK(enc)) {
        char kbuf[1472];
        ssize_t n;
        size_t want = (size_t)count;
        if (want > sizeof(kbuf))
            want = sizeof(kbuf);
        if (copy_from_user(kbuf, (const void *)buf, want) < 0) {
            fs_log_ret("write", -EFAULT);
            return -EFAULT;
        }
        n = sock_sendto(PROC_FD_SOCK_ID(enc), kbuf, want, 0, NULL);
        fs_log_ret("write", n);
        return n;
    }

    while (total < count) {
        size_t chunk = (size_t)(count - total);
        ssize_t n;
        if (chunk > sizeof(tmp))
            chunk = sizeof(tmp);
        if (copy_from_user(tmp, (const void *)(buf + total), chunk) < 0) {
            fs_log_ret("write", -1);
            return -1;
        }
        n = vfs_write(enc, tmp, chunk);
        if (n < 0) {
            ret = total > 0 ? total : -1;
            fs_log_ret("write", ret);
            return ret;
        }
        if (n > 0 && ((int)fd == STDOUT_FILENO || (int)fd == STDERR_FILENO)) {
            /* Legacy dx console mirror removed — stdout stays on VFS only. */
            (void)p;
        }
        total += n;
        if ((size_t)n < chunk)
            break;
    }
    fs_log_ret("write", total);
    return total;
}

static long do_open(long path, long flags)
{
    process_t *p = process_current();
    char upath[VFS_PATH_MAX];
    char kpath[VFS_PATH_MAX];
    int len;
    int vfd;
    int ufd;

    if (!p) {
        fs_log_ret("open", -1);
        return -1;
    }
    len = user_strlen((const char *)path, sizeof(upath));
    if (len < 0) {
        fs_log_ret("open", -1);
        return -1;
    }
    if (copy_from_user(upath, (const void *)path, (size_t)len + 1) < 0) {
        fs_log_ret("open", -1);
        return -1;
    }
    if (resolve_path(p, upath, kpath, sizeof(kpath)) < 0) {
            fs_log_ret("open", -1);
        return -1;
    }
    vfd = vfs_open(kpath, (int)flags);
    if (vfd < 0) {
        fs_log_ret("open", vfd);
        return -1;
    }

    ufd = process_alloc_fd(p, vfd);
    if (ufd < 0) {
        vfs_close(vfd);
        fs_log_ret("open", -1);
        return -1;
    }
    fs_log_ret("open", ufd);
    return ufd;
}

static long do_close(long fd)
{
    process_t *p = process_current();
    int enc;
    if (!p)
        return -1;

    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0)
        return -1;

    if (PROC_FD_IS_SOCK(enc)) {
        (void)sock_close(PROC_FD_SOCK_ID(enc));
    } else if (PROC_FD_IS_EPOLL(enc)) {
        (void)epoll_close_inst(PROC_FD_EPOLL_ID(enc));
    } else if ((int)fd > STDERR_FILENO) {
        vfs_close(enc);
    }

    process_free_fd(p, (int)fd);
    return 0;
}

static long do_getpid(void)
{
    return (long)process_getpid();
}

static long do_thread_create(long entry, long arg)
{
    if (!entry)
        return -EINVAL;
    return (long)process_thread_create((void (*)(void *))(uintptr_t)entry,
                                      (void *)(uintptr_t)arg);
}

static long do_thread_exit(long code)
{
    process_thread_exit((int)code);
    return 0;
}

static long do_thread_join(long tid, long status_ptr)
{
    int status = 0;
    long r = process_thread_join((pid_t)tid, status_ptr ? &status : NULL);
    if (r == 0 && status_ptr) {
        if (copy_to_user((void *)(uintptr_t)status_ptr, &status, sizeof(status)) < 0)
            return -EFAULT;
    }
    return r;
}

static long do_thread_detach(long tid)
{
    return process_thread_detach((pid_t)tid);
}

static long do_getppid(void)
{
    return (long)process_getppid();
}

/*
 * Timed suspend (PROC_SUSPENDED). SYS_SLEEP takes milliseconds; convert here
 * via scheduler_tick_us() (no userspace round-trip). Cap 60s. Timer IRQ already
 * drivers_poll()'s — do not re-poll here.
 */
#define SLEEP_MS_MAX 60000u

static uint64_t ms_to_sleep_ticks(uint32_t ms)
{
    uint32_t tick_us;
    uint64_t us, ticks;

    tick_us = scheduler_tick_us();
    if (tick_us == 0)
        tick_us = SCHED_TICK_US_DEFAULT;
    us = (uint64_t)ms * 1000u;
    ticks = (us + (uint64_t)tick_us - 1u) / (uint64_t)tick_us; /* round up */
    if (ticks == 0)
        ticks = 1;
    return ticks;
}

static void do_sleep_ticks(uint64_t ticks)
{
    process_t *p = process_current();
    uint64_t now;

    if (!p || ticks == 0)
        return;
    now = scheduler_tick_count();
    process_suspend(now + ticks);
    schedule();
}

/* Pure cooperative reschedule — timed sleep belongs to SYS_SLEEP. */
static long do_yield(long unused)
{
    (void)unused;
    schedule();
    return 0;
}

/* a1 = milliseconds. ms==0 → no-op (no yield). Cap SLEEP_MS_MAX. */
static long do_sleep(long ms)
{
    if (ms < 0)
        return -EINVAL;
    if (ms == 0)
        return 0;
    if ((uint32_t)ms > SLEEP_MS_MAX)
        ms = (long)SLEEP_MS_MAX;
    do_sleep_ticks(ms_to_sleep_ticks((uint32_t)ms));
    return 0;
}

static long do_sched_get(long outp)
{
    sched_params_t p;

    if (!outp)
        return -EINVAL;
    memset(&p, 0, sizeof(p));
    scheduler_get_params(&p);
    if (copy_to_user((void *)(uintptr_t)outp, &p, sizeof(p)) < 0)
        return -EFAULT;
    return 0;
}

static long do_sched_set(long tick_us, long life_us)
{
    if (tick_us < 0 || life_us < 0)
        return -EINVAL;
    return scheduler_set_params((uint32_t)tick_us, (uint32_t)life_us);
}

static long do_proc_wait(long last_gen, long timeout_ticks)
{
    process_t *p = process_current();
    proc_page_t *page = process_page_get();
    uint32_t lg = (uint32_t)last_gen;
    uint64_t now;

    process_snapshot_publish();
    if (!page)
        return 0;
    if (page->generation != lg)
        return (long)page->generation;

    if (!p)
        return (long)page->generation;

    if (timeout_ticks == 0)
        return (long)page->generation;
    if (timeout_ticks > 100000)
        timeout_ticks = 100000;

    now = scheduler_tick_count();
    p->proc_wait_gen = lg;
    if (timeout_ticks < 0)
        process_suspend(~(uint64_t)0);
    else
        process_suspend(now + (uint64_t)timeout_ticks);
    schedule();
    p->proc_wait_gen = 0;

    process_snapshot_publish();
    page = process_page_get();
    return page ? (long)page->generation : 0;
}

static long do_waitpid(long pid, long status_ptr, long options)
{
    int status = 0;
    pid_t waited = process_waitpid((pid_t)pid, status_ptr ? &status : NULL, (int)options);
    if (waited > 0 && status_ptr) {
        if (copy_to_user((void *)status_ptr, &status, sizeof(status)) < 0)
            return -EFAULT;
    }
    return (long)waited;
}

static long do_spawn(long path_ptr, long flags, long argv_ptr, long argc)
{
    process_t *p = process_current();
    char user_path[VFS_PATH_MAX];
    char full_path[VFS_PATH_MAX];
    char argv_storage[PROC_ARGC_MAX][PROC_ARGV_MAX];
    const char *kargv[PROC_ARGC_MAX + 1];
    uint32_t spawn_flags;
    int len;
    int copied_argc = 0;
    int rc;

    if (!p)
        return -ESRCH;

    len = user_strlen((const char *)path_ptr, sizeof(user_path));
    if (len < 0)
        return -EFAULT;
    if (copy_from_user(user_path, (const void *)path_ptr, (size_t)len + 1) < 0)
        return -EFAULT;

    rc = exec_resolve(user_path, full_path, sizeof(full_path));
    if (rc < 0)
        return rc;

    if (argv_ptr) {
        copied_argc = argv_copy_from_user(argv_storage, kargv, (int)argc, argv_ptr);
        if (copied_argc < 0)
            return copied_argc;
    }

    spawn_flags = (uint32_t)flags;
    if (spawn_flags == 0)
        spawn_flags = SPAWN_CONSOLE_HIDDEN;
    return (long)exec_spawn_path_flags(full_path, spawn_flags,
                                      copied_argc > 0 ? kargv : NULL, copied_argc);
}

static long do_console_show(long pid, long visible)
{
    /* Legacy dx console window — no-op without dx. */
    (void)pid;
    (void)visible;
    return 0;
}

static long do_kill(long pid)
{
    return (long)process_kill((pid_t)pid);
}

static long do_getargc(void)
{
    process_t *p = process_current();
    return (long)argv_proc_count(p);
}

static long do_getargv(long index, long buf_ptr, long buflen)
{
    process_t *p = process_current();
    char kbuf[PROC_ARGV_MAX];
    int len;

    if (!p)
        return -ESRCH;
    if (buflen <= 0 || buflen > (long)PROC_ARGV_MAX)
        return -EINVAL;

    len = argv_proc_get(p, (int)index, kbuf, (size_t)buflen);
    if (len < 0)
        return len;
    if (copy_to_user((void *)buf_ptr, kbuf, (size_t)len + 1) < 0)
        return -EFAULT;
    return len;
}

static long do_getenv(long name_ptr, long buf_ptr, long buflen)
{
    process_t *p = process_current();
    char key[ENV_KEY_MAX];
    char val[ENV_VAL_MAX];
    int len;
    int rc;

    if (!p)
        return -ESRCH;
    if (buflen <= 0)
        return -EINVAL;

    len = user_strlen((const char *)name_ptr, sizeof(key));
    if (len < 0)
        return -EFAULT;
    if (copy_from_user(key, (const void *)name_ptr, (size_t)len + 1) < 0)
        return -EFAULT;

    rc = env_get(p, key, val, sizeof(val));
    if (rc < 0)
        return rc;
    if ((size_t)rc >= (size_t)buflen)
        return -ERANGE;
    if (copy_to_user((void *)buf_ptr, val, (size_t)rc + 1) < 0)
        return -EFAULT;
    return rc;
}

static long do_setenv(long name_ptr, long val_ptr, long global_flag)
{
    process_t *p = process_current();
    char key[ENV_KEY_MAX];
    char val[ENV_VAL_MAX];
    int len;

    if (!p)
        return -ESRCH;

    len = user_strlen((const char *)name_ptr, sizeof(key));
    if (len < 0)
        return -EFAULT;
    if (copy_from_user(key, (const void *)name_ptr, (size_t)len + 1) < 0)
        return -EFAULT;

    if (!val_ptr)
        return (long)env_unset(p, key, global_flag != 0);

    len = user_strlen((const char *)val_ptr, sizeof(val));
    if (len < 0)
        return -EFAULT;
    if (copy_from_user(val, (const void *)val_ptr, (size_t)len + 1) < 0)
        return -EFAULT;

    return (long)env_set(p, key, val, global_flag != 0);
}

static long do_proc_list(long outp, long max_entries)
{
    /* Prefer shared snapshot - one publish, no per-call table storm. */
    proc_page_t *page;
    proc_list_entry_t chunk[16];
    int total;
    int copied;
    int want;

    if (max_entries < 0)
        return -EINVAL;

    process_snapshot_publish();
    page = process_page_get();
    if (page && page->magic == PROC_PAGE_MAGIC && (page->seq & 1u) == 0) {
        total = (int)page->process_count;
        if (!outp || max_entries == 0)
            return total;
        copied = (int)page->count;
        if (copied > max_entries)
            copied = (int)max_entries;
        if (copied > 0 &&
            copy_to_user((void *)outp, page->entries,
                         (size_t)copied * sizeof(page->entries[0])) < 0)
            return -EFAULT;
        return copied;
    }

    /* Fallback: walk in tiny stack chunks (never PROC_MAX / PROC_PAGE_MAX). */
    total = process_list(NULL, 0);
    if (!outp || max_entries == 0)
        return total;

    want = total;
    if (want > PROC_PAGE_MAX)
        want = PROC_PAGE_MAX;
    if ((long)want > max_entries)
        want = (int)max_entries;

    copied = 0;
    while (copied < want) {
        int batch = want - copied;
        int remain;

        if (batch > 16)
            batch = 16;
        (void)process_list_range(chunk, (size_t)batch, (size_t)copied);
        remain = total - copied;
        if (remain < batch)
            batch = remain;
        if (batch <= 0)
            break;
        if (copy_to_user((void *)((uintptr_t)outp + (size_t)copied * sizeof(chunk[0])),
                         chunk, (size_t)batch * sizeof(chunk[0])) < 0)
            return -EFAULT;
        copied += batch;
    }
    return copied;
}

static long do_proc_stat(long pid, long outp)
{
    proc_stat_t st;
    int rc;

    if (!outp)
        return -EFAULT;
    rc = process_stat((pid_t)pid, &st);
    if (rc < 0)
        return rc;
    if (copy_to_user((void *)outp, &st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

static long do_sysinfo(long outp)
{
    sys_info_t info;
    proc_page_t *page;
    int rc;

    if (!outp)
        return -EFAULT;

    process_snapshot_publish();
    page = process_page_get();
    if (page && page->magic == PROC_PAGE_MAGIC && (page->seq & 1u) == 0) {
        memset(&info, 0, sizeof(info));
        info.uptime_ticks = page->uptime_ticks;
        info.total_cpu_ticks = page->total_cpu_ticks;
        info.total_ram_bytes = page->total_ram_bytes;
        info.used_ram_bytes = page->used_ram_bytes;
        info.free_ram_bytes = page->free_ram_bytes;
        info.process_count = page->process_count;
        if (copy_to_user((void *)outp, &info, sizeof(info)) < 0)
            return -EFAULT;
        return 0;
    }

    rc = process_sysinfo(&info);
    if (rc < 0)
        return rc;
    if (copy_to_user((void *)outp, &info, sizeof(info)) < 0)
        return -EFAULT;
    return 0;
}

static long do_lseek(long fd, long off, long whence)
{
    process_t *p = process_current();
    int enc;
    if (!p)
        return -EBADF;
    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0)
        return -EBADF;
    if (PROC_FD_IS_SOCK(enc))
        return -ESPIPE;
    return (long)vfs_lseek(enc, (off_t)off, (int)whence);
}

static long do_mkdir(long path, long mode)
{
    process_t *p = process_current();
    char upath[VFS_PATH_MAX];
    char kpath[VFS_PATH_MAX];
    int len;
    if (!p)
        return -EFAULT;
    len = user_strlen((const char *)path, sizeof(upath));
    if (len < 0)
        return -EFAULT;
    if (copy_from_user(upath, (const void *)path, (size_t)len + 1) < 0)
        return -EFAULT;
    if (resolve_path(p, upath, kpath, sizeof(kpath)) < 0)
        return -EINVAL;
    return vfs_mkdir(kpath, (int)mode);
}

static long do_chdir(long path)
{
    process_t *p = process_leader(process_current());
    char upath[VFS_PATH_MAX];
    char kpath[VFS_PATH_MAX];
    int len, vfd;
    if (!p)
        return -EFAULT;
    len = user_strlen((const char *)path, sizeof(upath));
    if (len < 0)
        return -EFAULT;
    if (copy_from_user(upath, (const void *)path, (size_t)len + 1) < 0)
        return -EFAULT;
    if (resolve_path(p, upath, kpath, sizeof(kpath)) < 0)
        return -EINVAL;
    vfd = vfs_open(kpath, O_RDONLY | O_DIRECTORY);
    if (vfd < 0)
        return vfd;
    vfs_close(vfd);
    strncpy(p->cwd, kpath, sizeof(p->cwd) - 1);
    p->cwd[sizeof(p->cwd) - 1] = 0;
    return 0;
}

static long do_getcwd(long buf, long size)
{
    process_t *p = process_leader(process_current());
    size_t n;
    if (!p || !buf || size <= 0)
        return -EFAULT;
    n = strlen(p->cwd) + 1;
    if ((size_t)size < n)
        return -ERANGE;
    if (copy_to_user((void *)buf, p->cwd, n) < 0)
        return -EFAULT;
    return (long)n;
}

static long do_getdents(long fd, long buf, long count)
{
    process_t *p = process_current();
    vfs_dirent_t ents[32];
    int vfd, n;
    size_t max, bytes;

    if (!p || !buf || count <= 0)
        return -EINVAL;
    vfd = process_lookup_fd(p, (int)fd);
    if (vfd < 0)
        return -EBADF;
    if (PROC_FD_IS_SOCK(vfd))
        return -ENOTDIR;
    max = (size_t)count;
    if (max > sizeof(ents) / sizeof(ents[0]))
        max = sizeof(ents) / sizeof(ents[0]);
    n = vfs_readdir(vfd, ents, max);
    if (n < 0)
        return n;
    bytes = (size_t)n * sizeof(vfs_dirent_t);
    if (copy_to_user((void *)buf, ents, bytes) < 0)
        return -EFAULT;
    return n;
}

/* Root-only kernel: no multi-user identity. Always uid 0. */
static long do_getuid(void)
{
    (void)process_current();
    return 0;
}

static long do_geteuid(void)
{
    (void)process_current();
    return 0;
}

static long do_mount(long source, long target, long fstype, long flags, long data)
{
    char ksrc[128], ktgt[128], kfs[32];
    int len;

    memset(ksrc, 0, sizeof(ksrc));
    if (source) {
        len = user_strlen((const char *)source, sizeof(ksrc));
        if (len < 0 || copy_from_user(ksrc, (const void *)source, (size_t)len + 1) < 0)
            return -EFAULT;
    }
    len = user_strlen((const char *)target, sizeof(ktgt));
    if (len < 0 || copy_from_user(ktgt, (const void *)target, (size_t)len + 1) < 0)
        return -EFAULT;
    len = user_strlen((const char *)fstype, sizeof(kfs));
    if (len < 0 || copy_from_user(kfs, (const void *)fstype, (size_t)len + 1) < 0)
        return -EFAULT;
    (void)data;
    return vfs_mount(source ? ksrc : NULL, ktgt, kfs, (unsigned long)flags, NULL);
}

static long do_umount(long target, long flags)
{
    char ktgt[128];
    int len;
    len = user_strlen((const char *)target, sizeof(ktgt));
    if (len < 0 || copy_from_user(ktgt, (const void *)target, (size_t)len + 1) < 0)
        return -EFAULT;
    return vfs_umount(ktgt, (int)flags);
}

#define K_AIO_MAX 8
static vfs_aio_t g_kaios[K_AIO_MAX];
static int g_kaio_used[K_AIO_MAX];

static long do_aio_submit(long aiop)
{
    vfs_aio_t tmp;
    const vfs_api_t *api = vfs_api_get();
    process_t *p = process_current();
    int vfd, slot, rc;
    if (!api || !api->aio_submit || !p)
        return -ENOTSUP;
    if (copy_from_user(&tmp, (const void *)aiop, sizeof(tmp)) < 0)
        return -EFAULT;
    vfd = process_lookup_fd(p, tmp.fd);
    if (vfd < 0)
        return -EBADF;
    for (slot = 0; slot < K_AIO_MAX; slot++) {
        if (!g_kaio_used[slot])
            break;
    }
    if (slot >= K_AIO_MAX)
        return -EAGAIN;
    g_kaios[slot] = tmp;
    g_kaios[slot].fd = vfd;
    g_kaios[slot].done = 0;
    g_kaios[slot].complete = NULL;
    g_kaio_used[slot] = 1;
    rc = api->aio_submit(&g_kaios[slot]);
    if (rc < 0) {
        g_kaio_used[slot] = 0;
        return rc;
    }
    return slot;
}

static long do_aio_wait(long slot)
{
    const vfs_api_t *api = vfs_api_get();
    int rc;
    if (!api || !api->aio_wait)
        return -ENOTSUP;
    if (slot < 0 || slot >= K_AIO_MAX || !g_kaio_used[slot])
        return -EINVAL;
    rc = api->aio_wait(&g_kaios[slot]);
    g_kaio_used[slot] = 0;
    return rc;
}

static size_t disp_arg_size(uint32_t op)
{
    switch (op) {
    case DISP_OP_INFO:            return sizeof(disp_info);
    case DISP_OP_BUFFER_CREATE:   return sizeof(disp_buffer_create);
    case DISP_OP_BUFFER_DESTROY:
    case DISP_OP_BUFFER_UNMAP:
    case DISP_OP_TEXTURE_DESTROY:
    case DISP_OP_RT_DESTROY:
    case DISP_OP_FENCE_DESTROY:
    case DISP_OP_FENCE_SIGNAL:    return sizeof(disp_handle_arg);
    case DISP_OP_BUFFER_MAP:      return sizeof(disp_buffer_map);
    case DISP_OP_BUFFER_UPDATE:  return sizeof(disp_buffer_update);
    case DISP_OP_TEXTURE_CREATE:  return sizeof(disp_texture_create);
    case DISP_OP_TEXTURE_UPLOAD:  return sizeof(disp_texture_upload);
    case DISP_OP_TEXTURE_MAP:     return sizeof(disp_texture_map);
    case DISP_OP_RT_CREATE:       return sizeof(disp_rt_create);
    case DISP_OP_FENCE_CREATE:    return sizeof(disp_fence_create);
    case DISP_OP_FENCE_WAIT:      return sizeof(disp_fence_wait);
    case DISP_OP_SCANOUT:         return sizeof(disp_scanout);
    case DISP_OP_EXPORT:          return sizeof(disp_export);
    case DISP_OP_IMPORT:          return sizeof(disp_import);
    case DISP_OP_STATS:           return sizeof(disp_stats);
    case DISP_OP_SUBMIT:          return sizeof(disp_submit);
    case DISP_OP_CONNECTOR:       return sizeof(disp_connector_query);
    case DISP_OP_MODES:           return sizeof(disp_mode_query);
    case DISP_OP_COMMIT:          return sizeof(disp_commit);
    case DISP_OP_FB_OPEN:         return sizeof(disp_fb_open);
    case DISP_OP_PUBLISH:         return sizeof(disp_publish);
    case DISP_OP_LOOKUP:          return sizeof(disp_lookup);
    case DISP_OP_CONTEXT:         return sizeof(disp_context);
    case DISP_OP_QUEUE:           return sizeof(disp_queue_submit);
    case DISP_OP_BUNDLE:          return sizeof(disp_bundle_submit);
    case DISP_OP_BUNDLE_BIND:     return sizeof(disp_bundle_bind);
    case DISP_OP_RT_INFO:         return sizeof(disp_rt_info);
    default:                      return 0;
    }
}

static int disp_arg_writes_back(uint32_t op)
{
    switch (op) {
    case DISP_OP_INFO:
    case DISP_OP_BUFFER_CREATE:
    case DISP_OP_BUFFER_MAP:
    case DISP_OP_TEXTURE_CREATE:
    case DISP_OP_TEXTURE_MAP:
    case DISP_OP_RT_CREATE:
    case DISP_OP_FENCE_CREATE:
    case DISP_OP_EXPORT:
    case DISP_OP_IMPORT:
    case DISP_OP_STATS:
    case DISP_OP_CONNECTOR:
    case DISP_OP_MODES:
    case DISP_OP_COMMIT:
    case DISP_OP_FB_OPEN:
    case DISP_OP_PUBLISH:
    case DISP_OP_LOOKUP:
    case DISP_OP_CONTEXT:
    case DISP_OP_BUNDLE_BIND:
    case DISP_OP_RT_INFO:
        return 1;
    default:
        return 0;
    }
}

static long do_disp_call(long op, long argp)
{
    const display_controller_api_t *api = display_controller_api_get();
    process_t *p = process_leader(process_current());
    uint8_t karg[128];
    size_t sz;
    long rc;
    void *payload = NULL;
    uint32_t payload_len = 0;
    const void *user_payload = NULL;

    if (!api || !api->call || !p)
        return -1;
    if (op <= 0 || (uint32_t)op > 32)
        return -1;
    sz = disp_arg_size((uint32_t)op);
    if (sz == 0 || sz > sizeof(karg))
        return -1;
    if (!argp)
        return -1;
    memset(karg, 0, sizeof(karg));
    if (copy_from_user(karg, (const void *)argp, sz) < 0)
        return -1;

    if ((uint32_t)op == DISP_OP_BUFFER_UPDATE) {
        disp_buffer_update *u = (disp_buffer_update *)karg;
        user_payload = u->data;
        payload_len = u->len;
        if (!user_payload || payload_len == 0 || payload_len > (16u * 1024u * 1024u))
            return -1;
        payload = kmalloc(payload_len);
        if (!payload)
            return -1;
        if (copy_from_user(payload, user_payload, payload_len) < 0) {
            kfree(payload);
            return -1;
        }
        u->data = payload;
    } else if ((uint32_t)op == DISP_OP_TEXTURE_UPLOAD) {
        disp_texture_upload *u = (disp_texture_upload *)karg;
        user_payload = u->data;
        payload_len = u->len;
        if (!user_payload || payload_len == 0 || payload_len > (16u * 1024u * 1024u))
            return -1;
        payload = kmalloc(payload_len);
        if (!payload)
            return -1;
        if (copy_from_user(payload, user_payload, payload_len) < 0) {
            kfree(payload);
            return -1;
        }
        u->data = payload;
    } else if ((uint32_t)op == DISP_OP_BUNDLE) {
        disp_bundle_submit *u = (disp_bundle_submit *)karg;
        user_payload = u->bundle;
        payload_len = u->size;
        if (!user_payload || payload_len == 0 ||
            payload_len > DISP_MAX_SUBMIT_BYTES)
            return -1;
        payload = kmalloc(payload_len);
        if (!payload)
            return -1;
        if (copy_from_user(payload, user_payload, payload_len) < 0) {
            kfree(payload);
            return -1;
        }
        u->bundle = payload;
    } else if ((uint32_t)op == DISP_OP_QUEUE) {
        disp_queue_submit *u = (disp_queue_submit *)karg;
        user_payload = u->cmds;
        payload_len = u->size;
        if (!user_payload || payload_len == 0 ||
            payload_len > DISP_MAX_SUBMIT_BYTES)
            return -1;
        payload = kmalloc(payload_len);
        if (!payload)
            return -1;
        if (copy_from_user(payload, user_payload, payload_len) < 0) {
            kfree(payload);
            return -1;
        }
        u->cmds = payload;
    } else if ((uint32_t)op == DISP_OP_SUBMIT) {
        disp_submit *u = (disp_submit *)karg;
        user_payload = u->cmds;
        payload_len = u->size;
        if (!user_payload || payload_len == 0 || payload_len > DISP_MAX_SUBMIT_BYTES)
            return -1;
        payload = kmalloc(payload_len);
        if (!payload)
            return -1;
        if (copy_from_user(payload, user_payload, payload_len) < 0) {
            kfree(payload);
            return -1;
        }
        u->cmds = payload;
    }

    rc = api->call((uint32_t)op, karg, (uint32_t)p->pid);
    if (payload)
        kfree(payload);
    if (rc < 0)
        return rc;
    if (disp_arg_writes_back((uint32_t)op)) {
        if (copy_to_user((void *)argp, karg, sz) < 0)
            return -1;
    }
    return rc;
}

static long do_input_state(long outp)
{
    input_state_t st;
    const mouse_state_t *ms;

    memset(&st, 0, sizeof(st));
    drivers_poll();
    keyboard_poll();
    ms = mouse_get();
    if (!ms)
        return -1;
    st.mouse_x = ms->x;
    st.mouse_y = ms->y;
    st.buttons = ms->buttons;
    st.mods = keyboard_modifiers();
    st.focus_id = -1;
    st.hit_id = -1;
    st.wheel = mouse_consume_wheel();
    keyboard_keys_bitmap(st.keys);
    st.drag_id = -1;
    st.seq = input_event_seq();
    if (copy_to_user((void *)outp, &st, sizeof(st)) < 0)
        return -1;
    return 0;
}

static int copy_netif_name(long namep, char name[NETIF_NAME_MAX])
{
    int len;
    if (!namep) {
        name[0] = 0;
        return 0;
    }
    len = user_strlen((const char *)namep, NETIF_NAME_MAX);
    if (len < 0)
        return -EFAULT;
    if (copy_from_user(name, (const void *)namep, (size_t)len + 1) < 0)
        return -EFAULT;
    return 0;
}

static long do_netif_get(long namep, long outp)
{
    netif_info_t info;
    char name[NETIF_NAME_MAX];
    int rc;

    if (!outp)
        return -EFAULT;
    rc = copy_netif_name(namep, name);
    if (rc < 0)
        return rc;
    rc = netif_get_info(name[0] ? name : NULL, &info);
    if (rc < 0)
        return rc;
    if (copy_to_user((void *)outp, &info, sizeof(info)) < 0)
        return -EFAULT;
    return 0;
}

static long do_netif_set(long namep, long infop)
{
    netif_info_t info;
    char name[NETIF_NAME_MAX];
    int rc;

    if (!infop)
        return -EFAULT;
    rc = copy_netif_name(namep, name);
    if (rc < 0)
        return rc;
    if (copy_from_user(&info, (const void *)infop, sizeof(info)) < 0)
        return -EFAULT;
    return netif_set_info(name[0] ? name : NULL, &info);
}

static long do_dhcp_renew(long namep)
{
    char name[NETIF_NAME_MAX];
    int rc = copy_netif_name(namep, name);
    if (rc < 0)
        return rc;
    return netif_dhcp_renew(name[0] ? name : NULL);
}

static long do_listen(long fd, long backlog)
{
    process_t *p = process_current();
    int enc;
    if (!p)
        return -ESRCH;
    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0 || !PROC_FD_IS_SOCK(enc))
        return -ENOTSOCK;
    return sock_listen(PROC_FD_SOCK_ID(enc), (int)backlog);
}

static long do_accept(long fd, long outp)
{
    process_t *p = process_current();
    sockaddr_in_t addr;
    int enc, sid, ufd;
    if (!p)
        return -ESRCH;
    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0 || !PROC_FD_IS_SOCK(enc))
        return -ENOTSOCK;
    sid = sock_accept(PROC_FD_SOCK_ID(enc), outp ? &addr : NULL);
    if (sid < 0)
        return sid;
    ufd = process_alloc_sock_fd(p, sid);
    if (ufd < 0) {
        sock_close(sid);
        return -EMFILE;
    }
    if (outp && copy_to_user((void *)outp, &addr, sizeof(addr)) < 0) {
        process_free_fd(p, ufd);
        sock_close(sid);
        return -EFAULT;
    }
    return ufd;
}

static long do_send(long fd, long buf, long len)
{
    process_t *p = process_current();
    char kbuf[1024];
    int enc;
    size_t want, sent = 0;
    if (!p)
        return -ESRCH;
    if (len < 0)
        return -EINVAL;
    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0 || !PROC_FD_IS_SOCK(enc))
        return -ENOTSOCK;
    want = (size_t)len;
    while (sent < want) {
        size_t chunk = want - sent;
        ssize_t n;
        if (chunk > sizeof(kbuf))
            chunk = sizeof(kbuf);
        if (copy_from_user(kbuf, (const void *)(buf + sent), chunk) < 0)
            return sent > 0 ? (long)sent : -EFAULT;
        n = sock_send(PROC_FD_SOCK_ID(enc), kbuf, chunk, 0);
        if (n < 0)
            return sent > 0 ? (long)sent : n;
        sent += (size_t)n;
        if ((size_t)n < chunk)
            break;
    }
    return (long)sent;
}

static long do_recv(long fd, long buf, long len)
{
    process_t *p = process_current();
    char kbuf[1024];
    int enc;
    size_t want, got = 0;
    if (!p)
        return -ESRCH;
    if (len < 0)
        return -EINVAL;
    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0 || !PROC_FD_IS_SOCK(enc))
        return -ENOTSOCK;
    want = (size_t)len;
    while (got < want) {
        size_t chunk = want - got;
        ssize_t n;
        if (chunk > sizeof(kbuf))
            chunk = sizeof(kbuf);
        n = sock_recv(PROC_FD_SOCK_ID(enc), kbuf, chunk, 0);
        if (n < 0)
            return got > 0 ? (long)got : n;
        if (n == 0)
            break;
        if (copy_to_user((void *)(buf + got), kbuf, (size_t)n) < 0)
            return got > 0 ? (long)got : -EFAULT;
        got += (size_t)n;
        if ((size_t)n < chunk)
            break;
    }
    return (long)got;
}

static long do_shutdown(long fd, long how)
{
    process_t *p = process_current();
    int enc;
    if (!p)
        return -ESRCH;
    enc = process_lookup_fd(p, (int)fd);
    if (enc < 0 || !PROC_FD_IS_SOCK(enc))
        return -ENOTSOCK;
    return sock_shutdown(PROC_FD_SOCK_ID(enc), (int)how);
}

static long syscall_dispatch_inner(long n, long a1, long a2, long a3, long a4, long a5);

/* Diagnostic: which syscall was running when the kstack canary broke. */
static long g_last_syscall;

long syscall_dispatch(long n, long a1, long a2, long a3, long a4, long a5)
{
    process_t *cur = process_current();
    long r;

    if (cur && process_kstack_ok(cur) != 0) {
        if (process_kstack_report(cur, "syscall-enter"))
            kerr("[syscall] first hit while entering n=%d (last=%d)\n", (int)n,
                 (int)g_last_syscall);
    }
    r = syscall_dispatch_inner(n, a1, a2, a3, a4, a5);
    if (cur && process_kstack_ok(cur) != 0) {
        if (process_kstack_report(cur, "syscall-exit"))
            kerr("[syscall] first hit while inside n=%d\n", (int)n);
    }
    g_last_syscall = n;
    return r;
}

static long syscall_dispatch_inner(long n, long a1, long a2, long a3, long a4, long a5)
{
    process_t *cur = process_current();
    if (cur && cur->kill_pending && n != SYS_EXIT) {
        process_exit(137);
        return 0;
    }

    switch (n) {
    case SYS_EXIT:   return do_exit(a1);
    case SYS_READ:   return do_read(a1, a2, a3);
    case SYS_WRITE:  return do_write(a1, a2, a3);
    case SYS_OPEN:   return do_open(a1, a2);
    case SYS_CLOSE:  return do_close(a1);
    case SYS_CHDIR:  return do_chdir(a1);
    case SYS_LSEEK:  return do_lseek(a1, a2, a3);
    case SYS_MKDIR:  return do_mkdir(a1, a2);
    case SYS_MOUNT:  return do_mount(a1, a2, a3, a4, a5);
    case SYS_UMOUNT: return do_umount(a1, a2);
    case SYS_GETUID: return do_getuid();
    case SYS_GETEUID: return do_geteuid();
    case SYS_GETDENTS: return do_getdents(a1, a2, a3);
    case SYS_GETCWD: return do_getcwd(a1, a2);
    case SYS_AIO_SUBMIT: return do_aio_submit(a1);
    case SYS_AIO_WAIT:   return do_aio_wait(a1);
    case SYS_UNLINK: {
        char kpath[256];
        int len = user_strlen((const char *)a1, sizeof(kpath));
        const vfs_api_t *api = vfs_api_get();
        if (len < 0 || copy_from_user(kpath, (const void *)a1, (size_t)len + 1) < 0)
            return -EFAULT;
        if (!api || !api->unlink) return -ENOTSUP;
        return api->unlink(kpath);
    }
    case SYS_RMDIR: {
        char kpath[256];
        int len = user_strlen((const char *)a1, sizeof(kpath));
        const vfs_api_t *api = vfs_api_get();
        if (len < 0 || copy_from_user(kpath, (const void *)a1, (size_t)len + 1) < 0)
            return -EFAULT;
        if (!api || !api->rmdir) return -ENOTSUP;
        return api->rmdir(kpath);
    }
    case SYS_RENAME: {
        char a[256], b[256];
        int la, lb;
        const vfs_api_t *api = vfs_api_get();
        la = user_strlen((const char *)a1, sizeof(a));
        lb = user_strlen((const char *)a2, sizeof(b));
        if (la < 0 || lb < 0) return -EFAULT;
        if (copy_from_user(a, (const void *)a1, (size_t)la + 1) < 0) return -EFAULT;
        if (copy_from_user(b, (const void *)a2, (size_t)lb + 1) < 0) return -EFAULT;
        if (!api || !api->rename) return -ENOTSUP;
        return api->rename(a, b);
    }
    case SYS_MMAP: {
        process_t *p = process_current();
        int vfd = -1;
        if (!p) return -EFAULT;
        if ((int)a5 >= 0) {
            vfd = process_lookup_fd(p, (int)a5);
            if (vfd < 0) return -EBADF;
        }
        return mm_mmap(p, (uint32_t)a1, (size_t)a2, (int)a3, (int)a4, vfd, 0);
    }
    case SYS_MUNMAP:
        return mm_munmap(process_current(), (uint32_t)a1, (size_t)a2);
    case SYS_MSYNC:
        return mm_msync(process_current(), (uint32_t)a1, (size_t)a2, (int)a3);
    case SYS_MPROTECT:
        return mm_protect(process_current(), (uint32_t)a1, (size_t)a2, (int)a3);
    case SYS_FLOCK: {
        process_t *p = process_current();
        flock_t fl;
        const vfs_api_t *api = vfs_api_get();
        int vfd;
        if (!p || !api || !api->flock) return -ENOTSUP;
        vfd = process_lookup_fd(p, (int)a1);
        if (vfd < 0) return -EBADF;
        if (a3) {
            if (copy_from_user(&fl, (const void *)a3, sizeof(fl)) < 0)
                return -EFAULT;
        } else {
            memset(&fl, 0, sizeof(fl));
            fl.l_type = (int16_t)a2;
        }
        fl.l_pid = process_leader(p)->pid;
        return api->flock(vfd, (int)a2, &fl);
    }
    case SYS_GETXATTR: {
        char path[256], name[64];
        int lp, ln;
        const vfs_api_t *api = vfs_api_get();
        if (!api || !api->getxattr) return -ENOTSUP;
        lp = user_strlen((const char *)a1, sizeof(path));
        ln = user_strlen((const char *)a2, sizeof(name));
        if (lp < 0 || ln < 0) return -EFAULT;
        if (copy_from_user(path, (const void *)a1, (size_t)lp + 1) < 0) return -EFAULT;
        if (copy_from_user(name, (const void *)a2, (size_t)ln + 1) < 0) return -EFAULT;
        {
            char tmp[256];
            int n = api->getxattr(path, name, tmp, sizeof(tmp));
            if (n < 0) return n;
            if (a3 && a4) {
                size_t c = (size_t)n < (size_t)a4 ? (size_t)n : (size_t)a4;
                if (copy_to_user((void *)a3, tmp, c) < 0) return -EFAULT;
            }
            return n;
        }
    }
    case SYS_SETXATTR: {
        char path[256], name[64], val[256];
        int lp, ln;
        const vfs_api_t *api = vfs_api_get();
        if (!api || !api->setxattr) return -ENOTSUP;
        lp = user_strlen((const char *)a1, sizeof(path));
        ln = user_strlen((const char *)a2, sizeof(name));
        if (lp < 0 || ln < 0) return -EFAULT;
        if (copy_from_user(path, (const void *)a1, (size_t)lp + 1) < 0) return -EFAULT;
        if (copy_from_user(name, (const void *)a2, (size_t)ln + 1) < 0) return -EFAULT;
        if (a4 > (long)sizeof(val)) return -EINVAL;
        if (a4 && copy_from_user(val, (const void *)a3, (size_t)a4) < 0) return -EFAULT;
        return api->setxattr(path, name, val, (size_t)a4, (int)a5);
    }
    case SYS_LISTXATTR: {
        char path[256], list[512];
        int lp, n;
        const vfs_api_t *api = vfs_api_get();
        if (!api || !api->listxattr) return -ENOTSUP;
        lp = user_strlen((const char *)a1, sizeof(path));
        if (lp < 0 || copy_from_user(path, (const void *)a1, (size_t)lp + 1) < 0)
            return -EFAULT;
        n = api->listxattr(path, list, sizeof(list));
        if (n < 0) return n;
        if (a2 && a3) {
            size_t c = (size_t)n < (size_t)a3 ? (size_t)n : (size_t)a3;
            if (copy_to_user((void *)a2, list, c) < 0) return -EFAULT;
        }
        return n;
    }
    case SYS_REMOVEXATTR: {
        char path[256], name[64];
        int lp, ln;
        const vfs_api_t *api = vfs_api_get();
        if (!api || !api->removexattr) return -ENOTSUP;
        lp = user_strlen((const char *)a1, sizeof(path));
        ln = user_strlen((const char *)a2, sizeof(name));
        if (lp < 0 || ln < 0) return -EFAULT;
        if (copy_from_user(path, (const void *)a1, (size_t)lp + 1) < 0) return -EFAULT;
        if (copy_from_user(name, (const void *)a2, (size_t)ln + 1) < 0) return -EFAULT;
        return api->removexattr(path, name);
    }
    case SYS_FSNOTIFY_ADD: {
        char path[256];
        int lp;
        const vfs_api_t *api = vfs_api_get();
        if (!api || !api->fsnotify_add_watch) return -ENOTSUP;
        lp = user_strlen((const char *)a1, sizeof(path));
        if (lp < 0 || copy_from_user(path, (const void *)a1, (size_t)lp + 1) < 0)
            return -EFAULT;
        return api->fsnotify_add_watch(path, (uint32_t)a2);
    }
    case SYS_FSNOTIFY_RM: {
        const vfs_api_t *api = vfs_api_get();
        if (!api || !api->fsnotify_rm_watch) return -ENOTSUP;
        return api->fsnotify_rm_watch((int)a1);
    }
    case SYS_FSNOTIFY_READ: {
        fsnotify_event_t ev[16];
        const vfs_api_t *api = vfs_api_get();
        int n;
        size_t max;
        if (!api || !api->fsnotify_read) return -ENOTSUP;
        max = (size_t)a3;
        if (max > 16) max = 16;
        n = api->fsnotify_read((int)a1, ev, max);
        if (n < 0) return n;
        if (n && copy_to_user((void *)a2, ev, (size_t)n * sizeof(ev[0])) < 0)
            return -EFAULT;
        return n;
    }
    case SYS_MODULE_LOAD: {
        char path[256];
        int lp = user_strlen((const char *)a1, sizeof(path));
        if (lp < 0 || copy_from_user(path, (const void *)a1, (size_t)lp + 1) < 0)
            return -EFAULT;
        return module_load_path(path);
    }
    case SYS_SOCKET: {
        process_t *p = process_current();
        int sid, ufd;
        if (!p)
            return -ESRCH;
        sid = sock_create((int)a1, (int)a2, (int)a3);
        if (sid < 0)
            return sid;
        ufd = process_alloc_sock_fd(p, sid);
        if (ufd < 0) {
            sock_close(sid);
            return -EMFILE;
        }
        return ufd;
    }
    case SYS_BIND: {
        process_t *p = process_current();
        sockaddr_in_t addr;
        int enc;
        if (!p)
            return -ESRCH;
        enc = process_lookup_fd(p, (int)a1);
        if (enc < 0 || !PROC_FD_IS_SOCK(enc))
            return -ENOTSOCK;
        if (copy_from_user(&addr, (const void *)a2, sizeof(addr)) < 0)
            return -EFAULT;
        return sock_bind(PROC_FD_SOCK_ID(enc), &addr);
    }
    case SYS_CONNECT: {
        process_t *p = process_current();
        sockaddr_in_t addr;
        int enc;
        if (!p)
            return -ESRCH;
        enc = process_lookup_fd(p, (int)a1);
        if (enc < 0 || !PROC_FD_IS_SOCK(enc))
            return -ENOTSOCK;
        if (copy_from_user(&addr, (const void *)a2, sizeof(addr)) < 0)
            return -EFAULT;
        return sock_connect(PROC_FD_SOCK_ID(enc), &addr);
    }
    case SYS_SENDTO: {
        process_t *p = process_current();
        char kbuf[1472];
        sockaddr_in_t addr, *dstp = NULL;
        int enc;
        size_t len;
        ssize_t n;
        if (!p)
            return -ESRCH;
        enc = process_lookup_fd(p, (int)a1);
        if (enc < 0 || !PROC_FD_IS_SOCK(enc))
            return -ENOTSOCK;
        len = (size_t)a3;
        if (len > sizeof(kbuf))
            return -EMSGSIZE;
        if (len && copy_from_user(kbuf, (const void *)a2, len) < 0)
            return -EFAULT;
        if (a4) {
            if (copy_from_user(&addr, (const void *)a4, sizeof(addr)) < 0)
                return -EFAULT;
            dstp = &addr;
        }
        n = sock_sendto(PROC_FD_SOCK_ID(enc), kbuf, len, (int)a5, dstp);
        return n;
    }
    case SYS_RECVFROM: {
        process_t *p = process_current();
        char kbuf[1472];
        sockaddr_in_t addr;
        int enc;
        size_t len;
        ssize_t n;
        if (!p)
            return -ESRCH;
        enc = process_lookup_fd(p, (int)a1);
        if (enc < 0 || !PROC_FD_IS_SOCK(enc))
            return -ENOTSOCK;
        len = (size_t)a3;
        if (len > sizeof(kbuf))
            len = sizeof(kbuf);
        n = sock_recvfrom(PROC_FD_SOCK_ID(enc), kbuf, len, (int)a5, a4 ? &addr : NULL);
        if (n < 0)
            return n;
        if (n && copy_to_user((void *)a2, kbuf, (size_t)n) < 0)
            return -EFAULT;
        if (a4 && copy_to_user((void *)a4, &addr, sizeof(addr)) < 0)
            return -EFAULT;
        return n;
    }
    case SYS_EPOLL_CREATE1: {
        process_t *p = process_current();
        int eid, ufd;
        if (!p)
            return -ESRCH;
        eid = epoll_create_inst((int)a1);
        if (eid < 0)
            return eid;
        ufd = process_alloc_epoll_fd(p, eid);
        if (ufd < 0) {
            epoll_close_inst(eid);
            return -EMFILE;
        }
        return ufd;
    }
    case SYS_EPOLL_CTL: {
        process_t *p = process_current();
        epoll_event_t ev;
        int enc;
        if (!p)
            return -ESRCH;
        enc = process_lookup_fd(p, (int)a1);
        if (enc < 0 || !PROC_FD_IS_EPOLL(enc))
            return -EBADF;
        if (a2 != EPOLL_CTL_DEL) {
            if (!a4 || copy_from_user(&ev, (const void *)a4, sizeof(ev)) < 0)
                return -EFAULT;
        } else {
            memset(&ev, 0, sizeof(ev));
        }
        return epoll_ctl_inst(PROC_FD_EPOLL_ID(enc), (int)a2, (int)a3,
                              ev.events, ev.data);
    }
    case SYS_EPOLL_WAIT: {
        process_t *p = process_current();
        epoll_event_t kev[32];
        int enc, maxe, n, i;
        if (!p)
            return -ESRCH;
        enc = process_lookup_fd(p, (int)a1);
        if (enc < 0 || !PROC_FD_IS_EPOLL(enc))
            return -EBADF;
        maxe = (int)a3;
        if (maxe <= 0)
            return -EINVAL;
        if (maxe > (int)(sizeof(kev) / sizeof(kev[0])))
            maxe = (int)(sizeof(kev) / sizeof(kev[0]));
        n = epoll_wait_inst(PROC_FD_EPOLL_ID(enc), kev, maxe, (int)a4);
        if (n < 0)
            return n;
        for (i = 0; i < n; i++) {
            if (copy_to_user((void *)(a2 + (long)i * (long)sizeof(epoll_event_t)),
                             &kev[i], sizeof(kev[i])) < 0)
                return -EFAULT;
        }
        return n;
    }
    case SYS_FCNTL: {
        process_t *p = process_current();
        int enc, nb;
        if (!p)
            return -ESRCH;
        enc = process_lookup_fd(p, (int)a1);
        if (enc < 0)
            return -EBADF;
        if (!PROC_FD_IS_SOCK(enc))
            return -EINVAL;
        if ((int)a2 == F_GETFL) {
            nb = sock_get_nonblock(PROC_FD_SOCK_ID(enc));
            if (nb < 0)
                return nb;
            return nb ? O_NONBLOCK : 0;
        }
        if ((int)a2 == F_SETFL) {
            return sock_set_nonblock(PROC_FD_SOCK_ID(enc),
                                     ((int)a3 & O_NONBLOCK) ? 1 : 0);
        }
        return -EINVAL;
    }
    case SYS_NETIF_GET:
        return do_netif_get(a1, a2);
    case SYS_NETIF_SET:
        return do_netif_set(a1, a2);
    case SYS_DHCP_RENEW:
        return do_dhcp_renew(a1);
    case SYS_LISTEN:
        return do_listen(a1, a2);
    case SYS_ACCEPT:
        return do_accept(a1, a2);
    case SYS_SEND:
        return do_send(a1, a2, a3);
    case SYS_RECV:
        return do_recv(a1, a2, a3);
    case SYS_SHUTDOWN:
        return do_shutdown(a1, a2);
    case SYS_SPAWN:
        return do_spawn(a1, a2, a3, a4);
    case SYS_WAITPID:
        return do_waitpid(a1, a2, a3);
    case SYS_KILL:
        return do_kill(a1);
    case SYS_PROC_LIST:
        return do_proc_list(a1, a2);
    case SYS_PROC_STAT:
        return do_proc_stat(a1, a2);
    case SYS_SYSINFO:
        return do_sysinfo(a1);
    /* Service supervisor syscalls (Wave M). */
    case SYS_SERVICE_LIST:
        return service_syscall_list(a1, a2, a3);
    case SYS_SERVICE_START:
        return service_syscall_start(a1);
    case SYS_SERVICE_STOP:
        return service_syscall_stop(a1);
    case SYS_SERVICE_STATUS:
        return service_syscall_status(a1, a2);
    case SYS_GETENV:
        return do_getenv(a1, a2, a3);
    case SYS_SETENV:
        return do_setenv(a1, a2, a3);
    case SYS_CONSOLE_SHOW:
        return do_console_show(a1, a2);
    case SYS_GETARGC:
        return do_getargc();
    case SYS_GETARGV:
        return do_getargv(a1, a2, a3);
    case SYS_TIME_MAP: {
        time_page_t *tp = time_page_get();
        if (!tp || tp->magic != TIME_PAGE_MAGIC)
            return 0;
        return (long)(uintptr_t)tp;
    }
    case SYS_PROC_MAP: {
        proc_page_t *pp = process_page_get();
        if (!pp || pp->magic != PROC_PAGE_MAGIC)
            return 0;
        /* Consumers asked for a fresh sample - bypass idle throttle. */
        process_snapshot_mark_dirty();
        process_snapshot_publish();
        return (long)(uintptr_t)pp;
    }
    case SYS_PROC_WAIT:
        return do_proc_wait(a1, a2);
    case SYS_TIME_GET: {
        time_snapshot_t snap;
        memset(&snap, 0, sizeof(snap));
        snap.utc_nsec = time_utc_nsec_now();
        snap.mono_nsec = time_mono_nsec_now();
        {
            time_page_t *tp = time_page_get();
            if (tp) {
                snap.tz_offset_sec = tp->tz_offset_sec;
                snap.flags = tp->flags;
                memcpy(snap.tz_name, tp->tz_name, sizeof(snap.tz_name));
            }
        }
        if (copy_to_user((void *)a1, &snap, sizeof(snap)) < 0)
            return -1;
        return 0;
    }
    case SYS_TIME_SET: {
        uint64_t utc = ((uint64_t)(uint32_t)a2 << 32) | (uint64_t)(uint32_t)a1;
        return time_set_utc_nsec(utc);
    }
    case SYS_TIME_SETTZ: {
        char name[16];
        memset(name, 0, sizeof(name));
        if (a2) {
            int n = user_strlen((const char *)a2, sizeof(name));
            if (n < 0)
                return -1;
            if (n >= (int)sizeof(name))
                n = (int)sizeof(name) - 1;
            if (copy_from_user(name, (const void *)a2, (size_t)n + 1) < 0)
                return -1;
        }
        return time_set_timezone((int32_t)a1, name);
    }
    case SYS_TIME_SETFLAGS:
        return time_set_flags((uint32_t)a1);
    case SYS_GETPID: return do_getpid();
    case SYS_GETPPID: return do_getppid();
    case SYS_GETTID: return (long)process_gettid();
    case SYS_EVENT_CREATE: return (long)kevent_create();
    case SYS_EVENT_DESTROY: return (long)kevent_destroy((int)a1);
    case SYS_EVENT_WAIT: return kevent_wait((int)a1, a2);
    case SYS_EVENT_SIGNAL: return kevent_signal((int)a1);
    case SYS_EVENT_BROADCAST: return kevent_broadcast((int)a1);
    case SYS_INPUT_WAIT: return input_event_wait((int)a1, (uint32_t)a2, a3);
    case SYS_THREAD_CREATE: return do_thread_create(a1, a2);
    case SYS_THREAD_EXIT: return do_thread_exit(a1);
    case SYS_THREAD_JOIN: return do_thread_join(a1, a2);
    case SYS_THREAD_DETACH: return do_thread_detach(a1);
    case SYS_YIELD:  return do_yield(a1);
    case SYS_SLEEP:  return do_sleep(a1);
    case SYS_THREAD_SETPRIO: return process_set_priority((pid_t)a1, (int)a2);
    case SYS_THREAD_GETPRIO: return process_get_priority((pid_t)a1);
    case SYS_SCHED_GET: return do_sched_get(a1);
    case SYS_SCHED_SET: return do_sched_set(a1, a2);
    case SYS_FORK:   return -1;

    case SYS_INPUT_STATE:      return do_input_state(a1);
    case SYS_DISP_CALL:        return do_disp_call(a1, a2);

    case SYS_OPEN_PROCESS:
        return sys_open_process((pid_t)a1, (uint32_t)a2);
    case SYS_CLOSE_HANDLE:
        return sys_close_handle((int)a1);
    case SYS_READ_PROCESS_MEMORY: {
        size_t n = 0;
        uint8_t *kbuf;
        long rc;
        if (a4 <= 0 || a4 > (long)(256u * 1024u) || !a3)
            return -EINVAL;
        kbuf = (uint8_t *)kmalloc((size_t)a4);
        if (!kbuf)
            return -ENOMEM;
        rc = sys_read_process_memory((int)a1, (uint32_t)a2, kbuf, (size_t)a4, &n);
        if (rc >= 0 && n > 0) {
            if (copy_to_user((void *)a3, kbuf, n) < 0)
                rc = -EFAULT;
            else
                rc = (long)n;
        }
        kfree(kbuf);
        return rc;
    }
    case SYS_WRITE_PROCESS_MEMORY: {
        size_t n = 0;
        uint8_t *kbuf;
        long rc;
        if (a4 <= 0 || a4 > (long)(256u * 1024u) || !a3)
            return -EINVAL;
        kbuf = (uint8_t *)kmalloc((size_t)a4);
        if (!kbuf)
            return -ENOMEM;
        if (copy_from_user(kbuf, (const void *)a3, (size_t)a4) < 0) {
            kfree(kbuf);
            return -EFAULT;
        }
        rc = sys_write_process_memory((int)a1, (uint32_t)a2, kbuf, (size_t)a4, &n);
        kfree(kbuf);
        return rc >= 0 ? (long)n : rc;
    }
    case SYS_VIRTUAL_ALLOC:
        return sys_virtual_alloc((uint32_t)a1, (size_t)a2, (uint32_t)a3,
                                 (uint32_t)a4);
    case SYS_VIRTUAL_FREE:
        return sys_virtual_free((uint32_t)a1, (size_t)a2, (uint32_t)a3);
    case SYS_VIRTUAL_ALLOC_EX:
        return sys_virtual_alloc_ex((int)a1, (uint32_t)a2, (size_t)a3,
                                    (uint32_t)a4, (uint32_t)a5);
    case SYS_VIRTUAL_FREE_EX:
        return sys_virtual_free_ex((int)a1, (uint32_t)a2, (size_t)a3,
                                   (uint32_t)a4);
    case SYS_QUERY_PROCESS: {
        uint8_t tmp[128];
        long rc;
        if (a3 <= 0 || (size_t)a3 > sizeof(tmp) || !a2)
            return -EINVAL;
        rc = sys_query_process((int)a1, tmp, (size_t)a3);
        if (rc > 0 && copy_to_user((void *)a2, tmp, (size_t)rc) < 0)
            return -EFAULT;
        return rc;
    }
    case SYS_QUERY_PROCESS_VM: {
        uint8_t *tmp;
        long rc;
        if (a3 <= 0 || a3 > (long)(32u * sizeof(proc_vm_region_t)) || !a2)
            return -EINVAL;
        tmp = (uint8_t *)kmalloc((size_t)a3);
        if (!tmp)
            return -ENOMEM;
        rc = sys_query_process_vm((int)a1, tmp, (size_t)a3);
        if (rc > 0) {
            size_t bytes = (size_t)rc * sizeof(proc_vm_region_t);
            if (bytes > (size_t)a3)
                bytes = (size_t)a3;
            if (copy_to_user((void *)a2, tmp, bytes) < 0)
                rc = -EFAULT;
        }
        kfree(tmp);
        return rc;
    }

    default:         return -1;
    }
}

void syscall_init(void)
{
}

static long syscall0(long n)
{
    long ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(n) : "memory");
    return ret;
}

static long syscall1(long n, long a1)
{
    long ret;
    __asm__ volatile("int $0x80" : "=a"(ret) : "a"(n), "b"(a1) : "memory");
    return ret;
}

static long syscall3(long n, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile("int $0x80"
                 : "=a"(ret)
                 : "a"(n), "b"(a1), "c"(a2), "d"(a3)
                 : "memory");
    return ret;
}

long sys_exit(int code) { return syscall1(SYS_EXIT, code); }
long sys_getpid(void)   { return syscall0(SYS_GETPID); }
long sys_yield(void)    { return syscall0(SYS_YIELD); }

long sys_read(int fd, void *buf, size_t count)
{
    return syscall3(SYS_READ, fd, (long)buf, (long)count);
}

long sys_write(int fd, const void *buf, size_t count)
{
    return syscall3(SYS_WRITE, fd, (long)buf, (long)count);
}

long sys_open(const char *path, int flags)
{
    long ret;
    __asm__ volatile("int $0x80"
                 : "=a"(ret)
                 : "a"(SYS_OPEN), "b"(path), "c"(flags)
                 : "memory");
    return ret;
}

long sys_close(int fd) { return syscall1(SYS_CLOSE, fd); }
