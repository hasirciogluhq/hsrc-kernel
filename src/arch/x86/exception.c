#include <drivers/console/serial.h>
#include <kernel/log.h>
#include <kernel/mm.h>
#include <kernel/process.h>
#include <kernel/types.h>
#include <arch/x86/cpu.h>

typedef struct {
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t int_no, err_code;
    uint32_t eip, cs, eflags;
} exc_regs_t;

/*
 * Vector 14 is a *resolvable* condition for user threads: the stack reserve
 * faults in page by page, and a VMA page that was never touched gets mapped
 * from its backing. Only what mm_fault() refuses is a real fault.
 */
static int user_page_fault(exc_regs_t *r, process_t *p)
{
    uint32_t va = 0;
    int rc;

    __asm__ volatile("mov %%cr2, %0" : "=r"(va));
    if (!p || !p->is_user || (r->cs & 3) != 3)
        return -1;
    rc = mm_fault(p, va, r->err_code);
    if (rc == 0)
        return 0;
    if (rc == MM_FAULT_STACK_OVERFLOW)
        kwarn("[exc] stack overflow tid=%u va=0x%x esp=0x%x eip=0x%x\n",
              (uint32_t)p->tid, va, r->esp, r->eip);
    else
        kerr("[exc] page fault pid=%u va=0x%x err=0x%x eip=0x%x\n",
             (uint32_t)p->tid, va, r->err_code, r->eip);
    return -1;
}

void exc_dispatch(exc_regs_t *r)
{
    process_t *p = process_current();

    /*
     * #DB from the hardware write watchpoint (cpu_watch_write): report who
     * wrote and keep running. Debugging aid only - see task.md B2.
     */
    if (r->int_no == 1) {
        uint32_t dr6 = 0;
        __asm__ volatile("mov %%dr6, %0" : "=r"(dr6));
        __asm__ volatile("mov %0, %%dr6" ::"r"(0u) : "memory");
        cpu_watch_note_fault(r->eip);
        kwarn("[watch] write caught eip=0x%x dr6=0x%x tid=%u name=%s esp=0x%x\n",
              r->eip, dr6, p ? (uint32_t)p->tid : 0u,
              (p && p->name[0]) ? p->name : "?", r->esp);
        return;
    }

    if (r->int_no == 14 && user_page_fault(r, p) == 0)
        return; /* instruction retries: the page is there now */

    kerr("\n[exc] FATAL vector=%u err=0x%x eip=0x%x cs=0x%x\n",
             r->int_no, r->err_code, r->eip, r->cs);
    if (r->int_no == 14) {
        uint32_t cr2 = 0;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
        kwarn("[exc] cr2=0x%x\n", cr2);
    }
    kwarn("[exc] eax=0x%x ebx=0x%x ecx=0x%x edx=0x%x proc=%s\n", r->eax,
             r->ebx, r->ecx, r->edx,
             (p && p->name[0]) ? p->name : "(none)");

    /* User fault: tear down the process and keep the rest of the OS alive.
     * Kernel faults still halt - those are not recoverable here. */
    if (p && p->is_user && (r->cs & 3) == 3) {
        kerr("[exc] killing user process %s tid=%u\n",
                 p->name[0] ? p->name : "?", (uint32_t)p->tid);
        process_exit(139);
    }

    for (;;)
        __asm__ volatile("hlt");
}
