#include <kernel/kshell.h>

#include <kernel/bootmem.h>
#include <kernel/heap.h>
#include <kernel/ktimer.h>
#include <kernel/log.h>
#include <kernel/process.h>
#include <kernel/process_callbacks.h>
#include <kernel/scheduler.h>
#include <kernel/string.h>
#include <kernel/vfs.h>
#include <kernel/vfs_api.h>
#include <kernel/sync.h>
#include <drivers/console/serial.h>
#include <drivers/console/vga.h>
#include <drivers/input/keyboard.h>
#include <arch/x86/irq.h>

/*
 * Kernel console shell.
 *
 * Design notes:
 *   - reads from the PS/2 keyboard and falls back to COM1, so it works with
 *     "qemu -display none -serial stdio" (no framebuffer, no GUI at all);
 *   - prints through serial + VGA text, which needs no display driver;
 *   - runs as a kernel thread, so using it does not depend on /init, systemd,
 *     or any userspace binary being healthy.
 */

#define KSHELL_LINE_MAX 96

/*
 * Single output path: vga_putc mirrors every character to COM1, so printing
 * through the VGA text console reaches both the framebuffer-less QEMU
 * ("-display none -serial stdio") and a real screen. Printing to serial
 * directly as well would double every line.
 */
static void out(const char *s)
{
    vga_print(s);
}

static void out_u(uint32_t v)
{
    vga_print_uint(v);
}

/* Non-blocking character read: PS/2 keyboard first, then COM1. */
static int kshell_getc(void)
{
    int c = keyboard_getchar();

    if (c < 0)
        c = serial_getc();
    return c;
}

/* ---- commands ----------------------------------------------------------- */

static void cmd_help(void)
{
    out("commands:\n"
        "  help              this text\n"
        "  mem               heap and RAM usage\n"
        "  ps                process/thread table\n"
        "  sched             scheduler parameters and counters\n"
        "  timers            ktimer/workqueue state\n"
        "  proccb            process-callback registry and counters\n"
        "  ls [path]         list a directory\n"
        "  cat <path>        dump a file (text)\n"
        "  uptime            ticks since boot\n"
        "  kunit             run the kernel unit tests\n"
        "  init              start userspace /init\n"
        "  gui               start the GUI stack (needs display driver)\n"
        "  halt              stop the machine\n");
}

static void cmd_mem(void)
{
    sched_stats_t st;

    out("heap_used=");
    out_u((uint32_t)heap_used());
    out(" heap_free=");
    out_u((uint32_t)heap_free());
    out(" total_ram=");
    out_u(bootmem_total_ram());
    out("\n");
    scheduler_stats(&st);
    out("runnable=");
    out_u(st.runnable);
    out(" sleeping=");
    out_u(st.sleeping);
    out(" ctx_switches=");
    out_u((uint32_t)st.ctx_switches);
    out("\n");
}

static const char *state_name(proc_state_t s)
{
    switch (s) {
    case PROC_READY:
        return "ready";
    case PROC_RUNNING:
        return "run";
    case PROC_SUSPENDED:
        return "sleep";
    case PROC_ZOMBIE:
        return "zombie";
    default:
        return "unused";
    }
}

static void cmd_ps(void)
{
    process_t **tab = process_table();
    uint32_t n = 0;

    out("tid  pid  ppid state  cpu prio name\n");
    for (int i = 0; i < PROC_MAX; i++) {
        process_t *p = tab[i];

        if (!p || p->state == PROC_UNUSED)
            continue;
        out_u((uint32_t)p->tid);
        out("    ");
        out_u((uint32_t)p->pid);
        out("    ");
        out_u((uint32_t)p->ppid);
        out("    ");
        out(state_name(p->state));
        out("   ");
        out_u((uint32_t)(p->cpu < 0 ? 9 : p->cpu));
        out("    ");
        out_u((uint32_t)p->priority);
        out("    ");
        out(p->name[0] ? p->name : "?");
        out("\n");
        n++;
    }
    out("total=");
    out_u(n);
    out("\n");
}

static void cmd_sched(void)
{
    sched_params_t pr;
    sched_stats_t st;

    scheduler_get_params(&pr);
    scheduler_stats(&st);
    out("tick_us=");
    out_u(pr.tick_us);
    out(" life_us=");
    out_u(pr.thread_life_us);
    out(" cpus=");
    out_u(pr.cpu_count);
    out("\n");
    out("ctx_switches=");
    out_u((uint32_t)st.ctx_switches);
    out(" ticks=");
    out_u((uint32_t)st.ticks);
    out(" runnable=");
    out_u(st.runnable);
    out(" ready_peak=");
    out_u(st.ready_peak);
    out(" index_rebuilds=");
    out_u(st.ready_rebuilds);
    out("\n");
}

static void cmd_timers(void)
{
    out("ktimers pending=");
    out_u(ktimer_pending());
    out(" fired=");
    out_u(ktimer_fired_count());
    out(" workqueue=");
    out_u(workqueue_pending());
    out("\n");
}

static void cmd_proccb(void)
{
    process_callback_stats_t st;

    process_callbacks_stats(&st);
    out("open=");
    out_u(process_callbacks_active(PROCESS_CALLBACK_OPEN));
    out(" create=");
    out_u(process_callbacks_active(PROCESS_CALLBACK_CREATE));
    out(" exit=");
    out_u(process_callbacks_active(PROCESS_CALLBACK_EXIT));
    out(" notifications=");
    out_u(st.notifications);
    out(" denials=");
    out_u(st.denials);
    out(" masks=");
    out_u(st.masks);
    out(" faults=");
    out_u(st.faults);
    out(" reentrant=");
    out_u(st.reentrant_blocks);
    out("\n");
}

static void cmd_ls(const char *path)
{
    int fd;
    char buf[512];
    long n;
    uint32_t shown = 0;

    if (!path || !path[0])
        path = "/";
    fd = vfs_open(path, O_RDONLY);
    if (fd < 0) {
        out("cannot open ");
        out(path);
        out("\n");
        return;
    }
    for (;;) {
        long off = 0;

        n = vfs_readdir(fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        while (off + (long)sizeof(vfs_dirent_t) <= n) {
            const vfs_dirent_t *d = (const vfs_dirent_t *)(buf + off);

            out(d->type == 0x4000u ? "d " : "- ");
            out(d->name);
            out("\n");
            shown++;
            off += (long)sizeof(vfs_dirent_t);
        }
        if (shown >= 64u)
            break;
    }
    vfs_close(fd);
    if (!shown)
        out("(empty)\n");
}

static void cmd_cat(const char *path)
{
    int fd;
    char buf[129];
    long n;

    if (!path || !path[0]) {
        out("usage: cat <path>\n");
        return;
    }
    fd = vfs_open(path, O_RDONLY);
    if (fd < 0) {
        out("cannot open ");
        out(path);
        out("\n");
        return;
    }
    while ((n = vfs_read(fd, buf, 128)) > 0) {
        buf[n] = 0;
        out(buf);
    }
    vfs_close(fd);
    out("\n");
}

int kshell_exec(const char *line)
{
    char cmd[KSHELL_LINE_MAX];
    const char *arg;
    size_t i = 0;

    if (!line)
        return -1;
    while (*line == ' ')
        line++;
    while (line[i] && line[i] != ' ' && i + 1u < sizeof(cmd)) {
        cmd[i] = line[i];
        i++;
    }
    cmd[i] = 0;
    arg = line + i;
    while (*arg == ' ')
        arg++;

    if (!cmd[0])
        return 0;
    if (strcmp(cmd, "help") == 0) {
        cmd_help();
    } else if (strcmp(cmd, "mem") == 0) {
        cmd_mem();
    } else if (strcmp(cmd, "ps") == 0) {
        cmd_ps();
    } else if (strcmp(cmd, "sched") == 0) {
        cmd_sched();
    } else if (strcmp(cmd, "timers") == 0) {
        cmd_timers();
    } else if (strcmp(cmd, "proccb") == 0) {
        cmd_proccb();
    } else if (strcmp(cmd, "ls") == 0) {
        cmd_ls(arg);
    } else if (strcmp(cmd, "cat") == 0) {
        cmd_cat(arg);
    } else if (strcmp(cmd, "uptime") == 0) {
        out("ticks=");
        out_u((uint32_t)scheduler_tick_count());
        out("\n");
    } else if (strcmp(cmd, "halt") == 0) {
        out("halt\n");
        for (;;)
            __asm__ volatile("cli; hlt");
    } else {
        out("unknown command: ");
        out(cmd);
        out(" (try `help`)\n");
        return -1;
    }
    return 0;
}

/*
 * Polled console shell.
 *
 * It deliberately does NOT own a kernel thread: when kernel stacks or timer
 * delivery are what is broken, a shell that needs them is useless. The idle
 * loop already calls drivers_poll() once per pass; kshell_poll() rides along
 * there and only costs a few instructions when nothing is typed.
 */

static char   g_line[KSHELL_LINE_MAX];
static size_t g_len;
static int    g_ready;
static int    g_prompt_shown;
static uint32_t g_idle_polls;

void kshell_init(void)
{
    g_len = 0;
    g_ready = 0;
    g_prompt_shown = 0;
    g_idle_polls = 0;
    out("\n[kernel shell] console mode - type `help` for commands\nhsrc> ");
    g_prompt_shown = 1;
}

void kshell_poll(void)
{
    int c;

    if (!g_prompt_shown) {
        out("hsrc> ");
        g_prompt_shown = 1;
    }

    while ((c = kshell_getc()) >= 0) {
        g_idle_polls = 0;
        if (c == '\r' || c == '\n') {
            out("\n");
            g_line[g_len] = 0;
            g_len = 0;
            g_prompt_shown = 0;
            if (g_line[0])
                (void)kshell_exec(g_line);
            return; /* one command line per pass */
        }
        if (c == 0x7F || c == '\b') {
            if (g_len > 0) {
                char back[4] = {'\b', ' ', '\b', 0};
                g_len--;
                out(back);
            }
            continue;
        }
        if (c < 0x20 || c > 0x7E)
            continue;
        if (g_len + 1u < sizeof(g_line)) {
            char echo[2] = {(char)c, 0};
            g_line[g_len++] = (char)c;
            out(echo);
        }
    }

    /* Bound the "how long has input been silent" counter; it is only used to
     * avoid a busy loop on a machine with no keyboard and no serial. */
    if (g_idle_polls < 0xFFFFFFFFu)
        g_idle_polls++;
    (void)g_ready;
}
