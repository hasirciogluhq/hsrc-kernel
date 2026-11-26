#ifndef KERNEL_MM_H
#define KERNEL_MM_H

#include <kernel/types.h>

#define PAGE_SIZE 4096u
#define VMA_MAX   32

#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4

#define MAP_SHARED  1
#define MAP_PRIVATE 2
#define MAP_FIXED   0x10

struct process;
struct file;

typedef struct vma {
    uint32_t start;
    uint32_t end;
    uint32_t offset; /* file offset of start */
    int      prot;
    int      flags;
    int      fd;     /* vfs fd, -1 if anon */
    void    *pages;  /* contiguous physical backing */
    size_t   npages;
    int      used;
} vma_t;

void mm_init(void);
void *mm_alloc_pages(size_t npages);
void  mm_free_pages(void *ptr, size_t npages);

/* File-backed / anonymous mmap into the process address space. */
/*
 * Resolve a user page fault at `va` (err = CPU error code: bit0 present,
 * bit1 write, bit2 user). Returns 0 when the fault is now serviced and the
 * instruction can be retried, -1 when it is a real fault.
 *
 * Rules: an existing VMA page that is simply not mapped yet gets mapped from
 * its backing; the user stack grows downwards inside its contiguous reserve;
 * everything else is a genuine fault (the caller logs the address and kills).
 */
int  mm_fault(struct process *p, uint32_t va, uint32_t err);

/* Bytes of the stack mapped eagerly at exec time; the rest faults in. */
#define MM_STACK_EAGER_BYTES (64u * 1024u)

long mm_mmap(struct process *p, uint32_t addr, size_t len, int prot, int flags,
             int vfs_fd, off_t off);
int  mm_munmap(struct process *p, uint32_t addr, size_t len);
int  mm_msync(struct process *p, uint32_t addr, size_t len, int flags);

#endif
