#include <arch/x86/cpu.h>
#include <arch/x86/gdt.h>
#include <arch/x86/idt.h>
#include <arch/x86/irq.h>
#include <drivers/bus/pci.h>
#include <drivers/console/serial.h>
#include <drivers/console/vga.h>
#include <drivers/driver.h>
#include <kernel/boot_splash.h>
#include <kernel/bootmem.h>
#include <kernel/contracts/display.h>
#include <kernel/contracts/display_kmd.h>
#include <kernel/env.h>
#include <kernel/kunit.h>
#include <kernel/kshell.h>
#include <kernel/ktimer.h>
#include <kernel/ktimer.h>
#include <kernel/log.h>
#include <kernel/epoll.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/klock.h>
#include <kernel/ksym.h>
#include <kernel/string.h>
#include <kernel/mm.h>
#include <kernel/module.h>
#include <kernel/netif.h>
#include <kernel/proc_mem.h>
#include <kernel/process.h>
#include <kernel/scheduler.h>
#include <kernel/service.h>
#include <kernel/smp.h>
#include <kernel/socket.h>
#include <kernel/sync.h>
#include <kernel/syscall.h>
#include <kernel/time.h>
#include <kernel/userspace_boot.h>
#include <kernel/vfs.h>
#include <kernel/vmm.h>
#include <multiboot.h>

static void klog_heap(const char *tag) {
  klog(tag);
  klog(" heap_used=");
  serial_print_uint((uint32_t)heap_used());
  klog(" heap_free=");
  serial_print_uint((uint32_t)heap_free());
  klog("\n");
}

static int g_kunit_requested;

/* Entry point of the kunit kernel thread (needs ktimer.h for kthread_create). */
static void kunit_thread_entry(void *arg);
/*
 * Boot mode. Default is CONSOLE: no display stack, no splash, no window
 * manager - just the kernel text shell over serial/VGA. The GUI stays opt-in
 * (cmdline "gui=1" or boot.gui=1 in /etc/environment) while it is being
 * finished; that keeps QEMU headless ("-display none") and the boot fast.
 */
static int g_boot_gui;
static int g_boot_shell = 1;

static int starts_with(const char *s, const char *prefix)
{
  while (*prefix) {
    if (*s++ != *prefix++)
      return 0;
  }
  return 1;
}

/*
 * loglevel=0..4 in /etc/environment (0=err 1=warn 2=info 3=dbg 4=trace).
 * Read here because the root is only mounted once the fs modules are in.
 */
static void log_level_from_etc(void)
{
  char buf[512];
  int fd;
  long n;
  char *p;

  fd = vfs_open("/etc/environment", O_RDONLY);
  if (fd < 0)
    fd = vfs_open("/system/etc/environment", O_RDONLY);
  if (fd < 0)
    return;
  n = vfs_read(fd, buf, sizeof(buf) - 1u);
  vfs_close(fd);
  if (n <= 0)
    return;
  buf[n] = 0;

  p = buf;
  while (*p) {
    if (starts_with(p, "kunit=")) {
      g_kunit_requested = (p[6] == '1');
      if (g_kunit_requested)
        kinfo("[boot] kunit requested\n");
    }
    /* kstackpanic=1: a corrupted kernel stack stops the machine instead of
     * being reported once and survived (see process_kstack_report). */
    if (starts_with(p, "kstackpanic=")) {
      process_kstack_set_fatal(p[12] == '1');
      kinfo("[boot] kstackpanic=%d\n", process_kstack_fatal());
    }
    if (starts_with(p, "loglevel=")) {
      int v = 0;
      const char *q = p + 9;
      while (*q >= '0' && *q <= '9')
        v = v * 10 + (*q++ - '0');
      if (v < 0)
        v = 0;
      if (v > (int)KLOG_LEVEL_MAX)
        v = (int)KLOG_LEVEL_MAX;
      klog_set_level((klog_level_t)v);
      kinfo("[boot] log level %s\n", klog_level_name(klog_level()));
    }
    while (*p && *p != '\n')
      p++;
    if (*p == '\n')
      p++;
  }
}

static void kunit_thread_entry(void *arg)
{
  (void)arg;
  (void)kunit_run_all();
}

void kernel_main(uint32_t magic, multiboot_info_t *mbi) {
  bootmem_layout_t mem;

  serial_init();
  vga_init();
  klog("[boot] kernel_main\n");

  if (magic != MULTIBOOT_MAGIC) {
    klog("[boot] bad multiboot magic\n");
    vga_print("bad multiboot magic\n");
    for (;;)
      __asm__ volatile("hlt");
  }

  /*
   * Kernel command line (QEMU -append / GRUB). Used by scripts/test.sh so a
   * CI boot can enable tests without rewriting /etc/environment in the image.
   * Recognised: kunit=1, kstackpanic=1.
   */
  if ((mbi->flags & MULTIBOOT_INFO_CMDLINE) && mbi->cmdline) {
    const char *cmd = (const char *)(uintptr_t)mbi->cmdline;

    klog("[boot] cmdline: ");
    klog(cmd);
    klog("\n");
    if (strstr(cmd, "kunit=1")) {
      g_kunit_requested = 1;
      kinfo("[boot] kunit requested (cmdline)\n");
    }
    if (strstr(cmd, "kstackpanic=1"))
      process_kstack_set_fatal(1);
    if (strstr(cmd, "kstackwatch=1")) {
      process_kstack_set_watch(1);
      kinfo("[boot] kstack hardware watch on\n");
    }
    /* heappoison=1: 0xAA/0xDD fill + redzone checks (slow, for bug hunting). */
    if (strstr(cmd, "heappoison=1")) {
      heap_set_poison(1);
      kinfo("[boot] heap poison on\n");
    }
    if (strstr(cmd, "gui=1")) {
      g_boot_gui = 1;
      kinfo("[boot] GUI boot requested (cmdline)\n");
    }
    if (strstr(cmd, "shell=0"))
      g_boot_shell = 0;
    if (strstr(cmd, "gui=0")) {
      g_boot_gui = 0;
      g_boot_shell = 1;
    }
    {
      char *lp = strstr(cmd, "loglevel=");
      if (lp) {
        int v = 0;
        lp += 9;
        while (*lp >= '0' && *lp <= '9')
          v = v * 10 + (*lp++ - '0');
        if (v > (int)KLOG_LEVEL_MAX)
          v = (int)KLOG_LEVEL_MAX;
        klog_set_level((klog_level_t)v);
        kinfo("[boot] cmdline log level %s\n", klog_level_name(klog_level()));
      }
    }
  }

  /*
   * Heap lives in a Multiboot-discovered available region above the fixed
   * .exec load window (see bootmem). Avoid a huge .bss heap - loaders may
   * place the initrd inside the kernel BSS span and then zero it.
   */
  if (bootmem_init(mbi, &mem) < 0 || mem.heap_size == 0) {
    klog("[boot] bootmem_init FAILED\n");
    vga_print("bootmem_init failed\n");
    for (;;)
      __asm__ volatile("hlt");
  }
  heap_init((void *)(uintptr_t)mem.heap_phys, mem.heap_size);
  klog_hex("[boot] heap_phys=", mem.heap_phys);
  klog_uint("[boot] heap_size=", mem.heap_size);
  klog_uint("[boot] total_ram=", mem.total_ram_bytes);
  mm_init();
  {
    uint32_t pend = mem.phys_end;
    if (pend < mem.heap_phys + mem.heap_size)
      pend = mem.heap_phys + mem.heap_size;
    if (pend < mem.total_ram_bytes)
      pend = mem.total_ram_bytes;
    vmm_bootstrap(pend);
  }
  gdt_init();
  idt_init();
  cpu_init_bsp();
  klock_subsystem_init();
  irq_init(); /* STI+PIT: timer must not schedule until scheduler_start */
  klog("[boot] irq ready\n");
  syscall_init();
  vfs_init();
  netif_init();
  socket_init();
  epoll_init();
  ksym_init();
  process_init();
  proc_mem_init();
  sync_init();
  env_init();
  service_init();
  scheduler_init();
  klog("[boot] scheduler_init done\n");
  /* Deferred-work infrastructure (FAZ 3): timers + one kernel worker. */
  ktimer_init();
  workqueue_init();
  klog("[boot] ktimer/workqueue ready\n");
  smp_init();
  cpu_debug_dump();
  time_init();
  klog("[boot] core init done\n");

  driver_framework_init();

  /*
   * DisplayController: the framebuffer the bootloader handed over becomes
   * the first output sink. After the initrd modules load, the sink is
   * promoted to a GPU provider if one is present with a connected screen.
   */
  if ((mbi->flags & MULTIBOOT_INFO_FRAMEBUFFER) &&
      mbi->framebuffer_type == MULTIBOOT_FRAMEBUFFER_TYPE_RGB &&
      mbi->framebuffer_addr && mbi->framebuffer_width &&
      mbi->framebuffer_height) {
    if (display_controller_boot_sink((const void *)(uintptr_t)mbi->framebuffer_addr,
                                     mbi->framebuffer_width,
                                     mbi->framebuffer_height,
                                     mbi->framebuffer_pitch,
                                     (uint32_t)mbi->framebuffer_bpp) < 0)
      klog("[boot] boot sink rejected\n");
  } else {
    klog("[boot] no boot framebuffer sink\n");
  }

  pci_init();
  drivers_register_internal();
  driver_attach("vga");

  if (drivers_load_all(NULL) < 0) {
    klog("[boot] drivers_load_all FAILED\n");
    vga_print("drivers_load_all failed\n");
    for (;;)
      __asm__ volatile("hlt");
  }
  /* ps2_init used to mask the PIC; re-assert timer after driver load. */
  irq_ensure_timer_unmasked();
  klog("[boot] builtin drivers loaded\n");
  klog_heap("[boot]");

  klog("[boot] loading initrd modules...\n");
  if (modules_load_from_mbi(mbi) < 0) {
    klog("[boot] modules_load_from_mbi FAILED\n");
    vga_print("modules_load_from_mbi failed\n");
    for (;;)
      __asm__ volatile("hlt");
  }
  klog("[boot] modules loaded\n");
  klog_heap("[boot]");
  /* Post-boot sink handoff: boot FB → GPU connector/CRTC if one is live.
   * Done before the dump so the log shows the sink that will be used. */
  if (display_controller_sink_reselect() == 0)
    klog("[boot] sink handoff done\n");
  display_controller_boot_log();

  if (env_load_initrd() < 0)
    klog("[boot] env_load_initrd failed (using defaults)\n");
  /* Disk is / (FAT); env files live under the on-disk FHS. */
  if (env_load_file("/system/etc/environment") < 0 &&
      env_load_file("/applications/environment") < 0 &&
      env_load_file("/etc/environment") < 0)
    klog("[boot] no environment file on disk\n");

  {
    int fd = vfs_open("/system", O_RDONLY);
    if (fd < 0)
      klog("[boot] /system missing - OS package not on disk\n");
    else
      (void)vfs_close(fd);
    fd = vfs_open("/applications", O_RDONLY);
    if (fd < 0)
      klog("[boot] /applications missing - user apps not on disk\n");
    else
      (void)vfs_close(fd);
  }

  /*
   * Boot mode: GUI is opt-in. Without it the machine comes up as a pure text
   * console (kernel shell on serial + keyboard), which is what the QEMU
   * headless workflow ("-display none") wants while the desktop stack is being
   * finished.
   */
  if (g_boot_gui && gui_stack_ready()) {
    klog("[boot] GUI stack ready (display + DisplayController)\n");
    boot_splash_show();
  } else if (g_boot_gui) {
    klog("[boot] GUI requested but unavailable - falling back to console\n");
    if (display_controller_gpu_active() && !display_controller_api_get())
      klog("[boot] hint: GPU driver present but DisplayController callable "
           "interface is missing\n");
    g_boot_gui = 0;
    g_boot_shell = 1;
  } else {
    klog("[boot] console mode (no GUI) - kernel shell on serial/VGA\n");
  }

  service_register_builtin_defaults();

  log_level_from_etc();
  if (g_boot_gui) {
    userspace_boot();
    service_bind_existing_processes();
  }
  if (g_boot_shell)
    kshell_init();
  klog_heap("[boot]");

  {
    process_t **table = process_table();
    int i, n = 0;
    for (i = 0; i < PROC_MAX; i++) {
      if (table[i] && table[i]->state != PROC_UNUSED) {
        n++;
        klog("[boot] proc name=");
        klog(table[i]->name);
        klog(" pid=");
        serial_print_uint((uint32_t)table[i]->pid);
        klog(" user=");
        serial_print_uint((uint32_t)table[i]->is_user);
        klog("\n");
      }
    }
    klog_uint("[boot] ready processes=", (uint32_t)n);
  }

  /*
   * kunit runs in a kernel thread, after the scheduler is live: half of the
   * suite (kthread, workqueue, timers with real IRQs) cannot be tested from a
   * pre-scheduler context where nothing else ever runs.
   */
  if (g_kunit_requested) {
    if (kthread_create("kunit", kunit_thread_entry, NULL) <= 0)
      kerr("[kunit] could not start the test thread\n");
  }

  klog("[boot] scheduler_start\n");
  scheduler_start();
}
