#include <kernel/ksym.h>
#include <kernel/string.h>
#include <kernel/heap.h>
#include <kernel/module.h>
#include <kernel/contracts/display.h>
#include <kernel/vfs_api.h>
#include <kernel/block_api.h>
#include <kernel/netif.h>
#include <kernel/socket.h>
#include <kernel/epoll.h>
#include <kernel/initrd_store.h>
#include <kernel/process.h>
#include <kernel/process_callbacks.h>
#include <kernel/proc_mem.h>
#include <kernel/klock.h>
#include <kernel/log.h>
#include <kernel/irq.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/scheduler.h>
#include <kernel/vmm.h>
#include <arch/x86/irq.h>
#include <drivers/driver.h>
#include <drivers/bus/pci.h>
#include <kernel/types/display.h>
#include <kernel/contracts/display_kmd.h>
#include <drivers/console/vga.h>
#include <drivers/console/serial.h>
#include <drivers/input/mouse.h>
#include <drivers/input/keyboard.h>
#include <drivers/input/ps2.h>
#include <drivers/console/console.h>

uint64_t __udivdi3(uint64_t n, uint64_t d);
uint64_t __umoddi3(uint64_t n, uint64_t d);
uint64_t __udivmoddi4(uint64_t n, uint64_t d, uint64_t *rem);
int64_t  __divdi3(int64_t n, int64_t d);

static const ksym_t g_ksyms[] = {
    { "kmalloc",            (void *)kmalloc },
    { "kmalloc_aligned",    (void *)kmalloc_aligned },
    { "kfree",              (void *)kfree },
    { "heap_used",          (void *)heap_used },
    { "heap_free",          (void *)heap_free },

    { "vmm_identity_map_range", (void *)vmm_identity_map_range },
    { "vmm_unmap_pages",    (void *)vmm_unmap_pages },
    { "process_get",        (void *)process_get },
    { "process_callbacks_register",
      (void *)process_callbacks_register },
    { "process_callbacks_unregister", (void *)process_callbacks_unregister },
    { "process_callbacks_stats", (void *)process_callbacks_stats },

    { "memcpy",             (void *)memcpy },
    { "memset",             (void *)memset },
    { "memmove",            (void *)memmove },
    { "memcmp",             (void *)memcmp },

    { "__udivdi3",          (void *)__udivdi3 },
    { "__umoddi3",          (void *)__umoddi3 },
    { "__udivmoddi4",       (void *)__udivmoddi4 },
    { "__divdi3",           (void *)__divdi3 },
    { "strlen",             (void *)strlen },
    { "strcmp",             (void *)strcmp },
    { "strncmp",            (void *)strncmp },
    { "strcpy",             (void *)strcpy },
    { "strncpy",            (void *)strncpy },

    { "driver_register",    (void *)driver_register },
    { "driver_unregister",  (void *)driver_unregister },
    { "driver_load",        (void *)driver_load },
    { "driver_unload",      (void *)driver_unload },
    { "driver_find",        (void *)driver_find },
    { "driver_get_state",   (void *)driver_get_state },
    { "drivers_poll",       (void *)drivers_poll },

    { "pci_init",           (void *)pci_init },
    { "pci_config_read",    (void *)pci_config_read },
    { "pci_config_write",   (void *)pci_config_write },
    { "pci_config_read8",   (void *)pci_config_read8 },
    { "pci_config_read16",  (void *)pci_config_read16 },
    { "pci_config_write16", (void *)pci_config_write16 },
    { "pci_bar_addr",       (void *)pci_bar_addr },
    { "pci_bar_phys",       (void *)pci_bar_phys },
    { "pci_enable_bus_master", (void *)pci_enable_bus_master },
    { "pci_find",           (void *)pci_find },
    { "pci_find_class",     (void *)pci_find_class },
    { "pci_enumerate",      (void *)pci_enumerate },


    /* GPU kernel driver (KMD) contract — drivers call these from kmod_init. */
    { "display_controller_gpu_register",   (void *)display_controller_gpu_register },
    { "display_controller_gpu_unregister", (void *)display_controller_gpu_unregister },
    { "display_controller_gpu_active",     (void *)display_controller_gpu_active },
    { "display_controller_gpu_count",      (void *)display_controller_gpu_count },
    { "display_controller_gpu_at",         (void *)display_controller_gpu_at },
    { "display_controller_gpu_irq",        (void *)display_controller_gpu_irq },
    { "display_timing_dmt",                (void *)display_timing_dmt },
    { "display_controller_sink",            (void *)display_controller_sink },
    { "display_controller_boot_sink",       (void *)display_controller_boot_sink },
    { "display_controller_present",         (void *)display_controller_present },
    { "display_controller_connector_count", (void *)display_controller_connector_count },
    { "display_controller_connector_get",   (void *)display_controller_connector_get },
    { "display_controller_connector_modes", (void *)display_controller_connector_modes },
    { "display_controller_sink_reselect",   (void *)display_controller_sink_reselect },

    { "display_controller_api_register",  (void *)display_controller_api_register },
    { "display_controller_api_get",       (void *)display_controller_api_get },
    /* ---- kernel API: memory, logging, locks, events, time, IRQ ---------- */
    { "kzalloc",            (void *)kzalloc },
    { "kcalloc",            (void *)kcalloc },
    { "krealloc",           (void *)krealloc },
    { "kstrdup",            (void *)kstrdup },
    { "process_kstack_overlaps", (void *)process_kstack_overlaps },
    { "ksnprintf",          (void *)ksnprintf },
    { "klogf",              (void *)klogf },
    { "klogf_cat",          (void *)klogf_cat },
    { "klog_set_level",     (void *)klog_set_level },
    { "klog_level",         (void *)klog_level },
    { "kpanic",             (void *)kpanic },
    { "klock_init",         (void *)klock_init },
    { "klock_acquire",      (void *)klock_acquire },
    { "klock_release",      (void *)klock_release },
    { "kevent_create",      (void *)kevent_create },
    { "kevent_destroy",     (void *)kevent_destroy },
    { "kevent_wait",        (void *)kevent_wait },
    { "kevent_signal",      (void *)kevent_signal },
    { "kevent_broadcast",   (void *)kevent_broadcast },
    { "time_mono_nsec_now", (void *)time_mono_nsec_now },
    { "time_utc_nsec_now",  (void *)time_utc_nsec_now },
    { "time_rdtsc",         (void *)time_rdtsc },
    { "scheduler_tick_us",  (void *)scheduler_tick_us },
    { "scheduler_life_ticks", (void *)scheduler_life_ticks },
    { "irq_request",        (void *)irq_request },
    { "irq_free",           (void *)irq_free },
    { "irq_mask",           (void *)irq_mask },
    { "irq_unmask",         (void *)irq_unmask },
    { "irq_handler_count",  (void *)irq_handler_count },
    { "display_console_hold",                 (void *)display_console_hold },
    { "input_event_notify", (void *)input_event_notify },
    { "input_event_seq",    (void *)input_event_seq },

    { "vfs_api_register",   (void *)vfs_api_register },
    { "vfs_api_get",        (void *)vfs_api_get },
    { "block_api_register", (void *)block_api_register },
    { "block_api_get",      (void *)block_api_get },
    { "netif_register",     (void *)netif_register },
    { "netif_default",      (void *)netif_default },
    { "netif_by_name",      (void *)netif_by_name },
    { "netif_set_addr",     (void *)netif_set_addr },
    { "netif_input",        (void *)netif_input },
    { "netif_output",       (void *)netif_output },
    { "net_poll",           (void *)net_poll },
    { "sock_create",        (void *)sock_create },
    { "sock_bind",          (void *)sock_bind },
    { "sock_connect",       (void *)sock_connect },
    { "sock_listen",        (void *)sock_listen },
    { "sock_accept",        (void *)sock_accept },
    { "sock_sendto",        (void *)sock_sendto },
    { "sock_recvfrom",      (void *)sock_recvfrom },
    { "sock_send",          (void *)sock_send },
    { "sock_recv",          (void *)sock_recv },
    { "sock_shutdown",      (void *)sock_shutdown },
    { "sock_close",         (void *)sock_close },
    { "sock_poll_events",   (void *)sock_poll_events },
    { "epoll_create_inst",  (void *)epoll_create_inst },
    { "epoll_ctl_inst",     (void *)epoll_ctl_inst },
    { "epoll_wait_inst",    (void *)epoll_wait_inst },
    { "epoll_close_inst",   (void *)epoll_close_inst },
    { "initrd_store_get",   (void *)initrd_store_get },
    { "initrd_store_set",   (void *)initrd_store_set },
    { "process_current",    (void *)process_current },
    { "process_leader",     (void *)process_leader },
    { "process_by_tid",     (void *)process_by_tid },
    { "process_suspend",    (void *)process_suspend },
    { "process_block",      (void *)process_suspend },
    { "process_wake",       (void *)process_wake },
    { "process_set_priority", (void *)process_set_priority },
    { "process_get_priority", (void *)process_get_priority },
    { "schedule",           (void *)schedule },
    { "vmm_map_buf_user",   (void *)vmm_map_buf_user },
    { "proc_register_open_hook",   (void *)proc_register_open_hook },
    { "proc_unregister_open_hook", (void *)proc_unregister_open_hook },
    { "drv_heap_alloc",            (void *)drv_heap_alloc },
    { "drv_heap_free",             (void *)drv_heap_free },
    { "drv_vm_alloc_pages",        (void *)drv_vm_alloc_pages },
    { "drv_vm_free_pages",         (void *)drv_vm_free_pages },
    { "drv_open_process",          (void *)drv_open_process },
    { "drv_close_handle",          (void *)drv_close_handle },
    { "drv_read_process_memory",   (void *)drv_read_process_memory },
    { "drv_write_process_memory",  (void *)drv_write_process_memory },
    { "drv_virtual_alloc",         (void *)drv_virtual_alloc },
    { "drv_virtual_free",          (void *)drv_virtual_free },
    { "drv_virtual_alloc_ex",      (void *)drv_virtual_alloc_ex },
    { "drv_virtual_free_ex",       (void *)drv_virtual_free_ex },
    { "irq_timer_ticks",    (void *)irq_timer_ticks },
    { "modules_load_blob",  (void *)modules_load_blob },
    { "module_load_path",   (void *)module_load_path },
    { "module_find",        (void *)module_find },

    { "console_read",       (void *)console_read },
    { "console_write",      (void *)console_write },
    { "console_print",      (void *)console_print },

    { "vga_print",          (void *)vga_print },
    { "vga_putc",           (void *)vga_putc },
    { "vga_print_uint",     (void *)vga_print_uint },
    { "serial_print",       (void *)serial_print },
    { "serial_putc",        (void *)serial_putc },
    { "serial_print_uint",  (void *)serial_print_uint },
    { "serial_print_hex",   (void *)serial_print_hex },
    { "klog",               (void *)klog },
    { "klog_uint",          (void *)klog_uint },
    { "klog_hex",           (void *)klog_hex },

    { "mouse_get",            (void *)mouse_get },
    { "mouse_pop_event",      (void *)mouse_pop_event },
    { "mouse_consume_wheel",  (void *)mouse_consume_wheel },
    { "mouse_set_bounds",     (void *)mouse_set_bounds },
    { "keyboard_getchar",   (void *)keyboard_getchar },
    { "keyboard_modifiers", (void *)keyboard_modifiers },
    { "keyboard_keys_bitmap", (void *)keyboard_keys_bitmap },
    { "ps2_poll",           (void *)ps2_poll },

    { "ksym_lookup",        (void *)ksym_lookup },

    { NULL, NULL }
};

void ksym_init(void)
{
}

void *ksym_lookup(const char *name)
{
    size_t i;
    if (!name)
        return NULL;
    for (i = 0; g_ksyms[i].name; i++) {
        if (strcmp(g_ksyms[i].name, name) == 0)
            return g_ksyms[i].addr;
    }
    return NULL;
}
